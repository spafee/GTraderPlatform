package main

import (
	"cmp"
	"fmt"
	"maps"
	"slices"
	"strconv"
	"strings"
)

// Owner receipts use process-local integers. Bind each to its original
// account or contract name as well as the family and currency when sealing.
type deskCut struct {
	Master, Currency, Names, Receipt string
}

func (d *traderDesk) checkpoints(exited map[*traderBook]bool) ([]deskCut, error) {
	cuts := make([]deskCut, 0, len(d.books))
	for key, b := range d.books {
		if b == nil || b.frozen || b.done == nil || key[0] != b.master || key[1] == "" || b.ownerVersion == 0 {
			return nil, errHandoff
		}
		dead := b.stopped()
		if dead {
			if exited == nil || b.exitErr == nil {
				return nil, errHandoff
			}
			exited[b] = true
		}
		cut, err := d.checkpoint(b, key[1], dead)
		if err != nil {
			return nil, err
		}
		cuts = append(cuts, cut)
	}
	slices.SortFunc(cuts, func(a, b deskCut) int {
		return cmp.Or(cmp.Compare(a.Master, b.Master), cmp.Compare(a.Currency, b.Currency))
	})
	return cuts, nil
}

func (d *traderDesk) checkpoint(b *traderBook, currency string, dead bool) (deskCut, error) {
	var names, want strings.Builder
	ids := b.ids
	var accounts []string
	for id := range b.check.remaining {
		accounts = append(accounts, id)
	}
	slices.SortFunc(accounts, func(a, c string) int { return cmp.Compare(ids[a], ids[c]) })
	for _, id := range accounts {
		base, ok := b.opening[id]
		if !ok || ids[id] <= 0 {
			return deskCut{}, errHandoff
		}
		fmt.Fprintf(&names, "balance %d %q\n", ids[id], id)
		fmt.Fprintln(&want, "balance", ids[id], base.version, base.cash, b.check.remaining[id])
	}
	type totals struct{ working, confirmed int64 }
	qty := make(map[[2]string]totals)
	for _, o := range d.orders {
		if o.book != b {
			continue
		}
		k := [2]string{o.order.Account, o.order.Contract}
		if !b.scopes[k] {
			return deskCut{}, errHandoff
		}
		u := qty[k]
		u.working += int64(o.decision.Working)
		u.confirmed += int64(o.decision.Cancelled)
		qty[k] = u
	}
	night := map[[2]string]int64{}
	for _, lot := range b.check.inventory {
		if lot.overnight {
			night[[2]string{lot.key.account, lot.key.contract}] += int64(lot.lots)
		}
	}
	var scopes [][2]string
	for k := range b.scopes {
		scopes = append(scopes, k)
	}
	slices.SortFunc(scopes, func(a, c [2]string) int {
		return cmp.Or(cmp.Compare(ids[a[0]], ids[c[0]]), cmp.Compare(ids[a[1]], ids[c[1]]))
	})
	for _, k := range scopes {
		a, c := ids[k[0]], ids[k[1]]
		if a <= 0 || c <= 0 {
			return deskCut{}, errHandoff
		}
		u := b.check.usage[k]
		fmt.Fprintf(&names, "scope %d %q %d %q\n", a, k[0], c, k[1])
		fmt.Fprintln(&want, "scope", a, c, qty[k].working, qty[k].confirmed, u.Gross, u.Day, b.check.positions[k], night[k])
	}
	// Match execution order, including split locks. A flat net position
	// can still have two funded sides or different counter generations.
	n := len(accounts) + len(scopes)
	for _, lot := range b.check.inventory {
		if lot.lots == 0 {
			continue
		}
		k := lot.key
		account, contract, counter := ids[k.account], ids[k.contract], ids[k.counter]
		if lot.lots < 0 || account <= 0 || contract <= 0 || counter <= 0 || !b.scopes[[2]string{k.account, k.contract}] {
			return deskCut{}, errHandoff
		}
		line, err := b.parcelLine(lot)
		if err != nil {
			return deskCut{}, err
		}
		fmt.Fprintf(&names, "parcel %d %q %d %q %d %q %q %d\n", account, k.account, contract, k.contract, counter, k.counter, lot.market, lot.cutRow)
		fmt.Fprintln(&want, "parcel", line)
		n++
	}
	markets := slices.Sorted(maps.Keys(b.closings))
	slices.SortFunc(markets, func(a, c string) int { return cmp.Compare(ids[a], ids[c]) })
	for _, market := range markets {
		cut := b.closings[market]
		fmt.Fprintf(&names, "cutoff %q %s %s %s\n", market, cut.stamp, cut.digest, cut.applied)
		if cut.receipt != "" {
			want.WriteString(cut.receipt)
			n++
		}
	}
	for _, contract := range slices.Sorted(maps.Keys(b.market)) {
		p := b.market[contract]
		fmt.Fprintf(&names, "market %q %d %d\n", contract, p.sequence, p.exchange)
	}
	// d.orders is in book admission order even with interleaved books.
	for _, o := range d.orders {
		r, q := o.decision, o.order
		if o.book != b || r.Working == 0 {
			continue
		}
		pending := 0
		if o.pending {
			pending = 1
		}
		fmt.Fprintf(&names, "working %s %q %q %d %q %q\n", r.Token, q.Trader, o.request, o.row, q.Strategy, r.Counter)
		fmt.Fprintln(&want, "working", r.Token, ids[q.Account], ids[q.Trader], ids[q.Contract], ids[r.Counter], r.CounterVersion, r.Executed, r.Working, pending, r.margin-r.filledMargin, r.fee-r.filledFee, q.overnightCode())
		n++
	}
	for _, s := range b.signals {
		fmt.Fprintf(&names, "signal %d %q %q %q %q\n", s.id, s.trader, s.strategy, s.account, s.contract)
		want.WriteString(s.proof)
		n++
	}
	// The proof must originate from the owner at exactly the last verified
	// transition. Never manufacture it from the Go ledger after an exit.
	if b.lastImage == "" || b.lastImage != want.String()+b.expectedCut(b.ownerVersion) {
		return deskCut{}, errHandoff
	}
	if !dead {
		out, err := b.readOwner(fmt.Sprintln(ids[b.master], -3), n, false)
		if err != nil || out.String()+out.cut != b.lastImage {
			return deskCut{}, errHandoff
		}
	}
	return deskCut{b.master, currency, names.String(), b.lastImage}, nil
}

func (b *traderBook) parcelLine(lot fillParcel) (string, error) {
	k := lot.key
	account, contract, counter := b.ids[k.account], b.ids[k.contract], b.ids[k.counter]
	var claim int64
	if lot.token != "" {
		serial, err := strconv.ParseInt(lot.token, 10, 64)
		if err != nil || serial <= 0 || strconv.FormatInt(serial, 10) != lot.token {
			return "", errHandoff
		}
		claim = serial
	}
	side := 0
	if k.short {
		side = 1
	}
	var q familyOrder
	q.Purpose, q.Overnight = k.purpose, lot.overnight
	return strings.TrimSpace(fmt.Sprintln(account, contract, counter, k.version, q.purposeCode(), side, k.multiplier, lot.lots, claim, lot.value, lot.margin, q.overnightCode())), nil
}
