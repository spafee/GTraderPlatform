package main

import (
	"fmt"
	"maps"
	"math"
	"slices"
	"strings"
)

// Only an internal controller may supply approved per-lot minor units.
// Do not bind this type to an HTTP request. A cut is pinned to one desk.
type deskSettlement struct {
	Epoch, Master, Currency, Market, Day          string
	Calendar, CalendarVersion, OwnerCut, Revision uint64
	CutDigest, Source                             string
	Marks                                         []deskMark
}
type deskMark struct {
	Value, Margin, PnL int64
}
type deskClosing struct {
	stamp, digest, applied, receipt, source string
	boundary                                deskSettlement
	revision                                uint64
	parcels                                 dayInventory
}
type deskAdjustment struct{ margin, pnl int64 }

// Try the same single owner as admission. No SQL or settlement calculation
// is performed while waiting for ownership. Only verified events are kept.
func (d *traderDesk) postSettlement(q deskSettlement) (string, error) {
	if !d.mu.TryLock() {
		return "", bookConflict("模拟账簿正忙")
	}
	defer d.mu.Unlock()
	if d.sealed || d.journal == nil || d.journal.Version != 9 || len(q.Marks) > 1024 {
		return "", errHandoff
	}
	q.Marks = slices.Clone(q.Marks)
	digest, repeat, err := d.applySettlement(q, false)
	if err != nil {
		return "", err
	}
	if !repeat {
		d.journal.Events = append(d.journal.Events, deskEvent{Settlement: &q, Expected: []byte(digest)})
		d.publishFunds()
	}
	return digest, nil
}

func (d *traderDesk) applySettlement(q deskSettlement, restoring bool) (string, bool, error) {
	b := d.books[[2]string{q.Master, q.Currency}]
	if b == nil || b.frozen || !b.retainProof || b.stopped() || q.Epoch == "" || q.Epoch != d.epoch ||
		q.Day != tradeDay || !opsDate(q.Day) || q.Calendar == 0 || q.CalendarVersion == 0 ||
		q.OwnerCut == 0 || q.Market == "" || b.ids[q.Market] <= 0 || len(q.Marks) > 1024 {
		return "", false, errHandoff
	}
	suffix := fmt.Sprintf("%d %d %d %d %s", b.ids[q.Market], q.OwnerCut, q.Calendar, q.CalendarVersion, strings.ReplaceAll(q.Day, "-", ""))
	stamp := fmt.Sprintf("%d %s", b.ids[b.master], suffix)
	cut, exists := b.closings[q.Market]
	var input, want strings.Builder
	next := *b.check
	next.inventory = slices.Clone(next.inventory)
	next.remaining = maps.Clone(next.remaining)
	adjustments := maps.Clone(b.marks)
	if adjustments == nil {
		adjustments = map[string]deskAdjustment{}
	}
	version := b.ownerVersion
	if q.Revision == 0 {
		if len(q.Marks) != 0 || q.Source != "" || q.CutDigest != "" {
			return "", false, errHandoff
		}
		if exists {
			if stamp != cut.stamp {
				return "", false, errHandoff
			}
			return cut.digest, true, nil
		}
		if version != q.OwnerCut || len(b.closings) >= 32 {
			return "", false, errHandoff
		}
		found := false
		for _, o := range d.orders {
			if o.book == b && o.decision.Quote.Market == q.Market {
				found = true
				break
			}
		}
		if !found {
			return "", false, errHandoff
		}
		cut.stamp, cut.boundary = stamp, q
		var body strings.Builder
		for i, lot := range next.inventory {
			if lot.lots == 0 || lot.market != q.Market {
				continue
			}
			line, err := b.parcelLine(lot)
			if err != nil {
				return "", false, err
			}
			fmt.Fprintln(&body, "parcel", line)
			cut.parcels = append(cut.parcels, lot)
			next.inventory[i].cutRow = len(cut.parcels)
		}
		fmt.Fprintln(&input, b.ids[b.master], -6, suffix)
		fmt.Fprintln(&want, "cutoff", stamp, len(cut.parcels))
		want.WriteString(body.String())
		digest, err := fundDigest(q, want.String(), b.lastImage, b.ids)
		if err != nil {
			return "", false, err
		}
		cut.digest = digest
	} else {
		if !exists || stamp != cut.stamp || q.CutDigest != cut.digest || !validText(q.Source, 128) || len(q.Marks) != len(cut.parcels) {
			return "", false, errHandoff
		}
		digest, err := fundDigest(q)
		if err != nil {
			return "", false, err
		}
		if q.Revision == cut.revision && digest == cut.applied {
			return digest, true, nil
		}
		if q.Revision != cut.revision+1 {
			return "", false, errHandoff
		}
		fmt.Fprintln(&input, b.ids[b.master], -7, suffix, q.Revision, len(q.Marks))
		prices := map[string][2]int64{}
		for i, m := range q.Marks {
			lot := cut.parcels[i]
			k := lot.key
			n := int64(lot.lots)
			price := [2]int64{m.Value, k.multiplier}
			if prior, ok := prices[k.contract]; ok && prior != price {
				return "", false, errHandoff
			}
			prices[k.contract] = price
			if n <= 0 || m.Value <= 0 || m.Margin <= 0 || m.Value > math.MaxInt64/n || m.Margin > math.MaxInt64/n || lot.value <= 0 || lot.value > math.MaxInt64/n || lot.gain(m.Value) != m.PnL {
				return "", false, errHandoff
			}
			line, err := b.parcelLine(lot)
			if err != nil {
				return "", false, err
			}
			fmt.Fprintln(&input, line, m.Value, m.Margin, m.PnL)
		}
		for i, lot := range next.inventory {
			if lot.lots == 0 || lot.market != q.Market || lot.cutRow == 0 {
				continue
			}
			if lot.cutRow < 1 || lot.cutRow > len(q.Marks) {
				return "", false, errHandoff
			}
			original := cut.parcels[lot.cutRow-1]
			if lot.key != original.key || lot.lots < 0 || lot.lots > original.lots {
				return "", false, errHandoff
			}
			m := q.Marks[lot.cutRow-1]
			margin := m.Margin * int64(lot.lots)
			delta, pnl := margin-lot.margin, lot.gain(m.Value)
			id := lot.key.account
			adj := adjustments[id]
			balance, exists := next.remaining[id]
			var ok bool
			if !exists {
				return "", false, errHandoff
			}
			if adj.margin, ok = checkedCash(adj.margin, delta); !ok {
				return "", false, errHandoff
			}
			if adj.pnl, ok = checkedCash(adj.pnl, pnl); !ok {
				return "", false, errHandoff
			}
			if next.remaining[id], ok = markCash(balance, delta, pnl); !ok {
				return "", false, errHandoff
			}
			if next.family, ok = markCash(next.family, delta, pnl); !ok {
				return "", false, errHandoff
			}
			adjustments[id] = adj
			next.inventory[i].margin, next.inventory[i].value = margin, m.Value
		}
		version++
		cut.revision, cut.applied, cut.source = q.Revision, digest, q.Source
		cut.receipt = fmt.Sprintln("published", stamp, q.Revision, version)
		want.WriteString(cut.receipt)
	}
	// Both idempotent returns above need no event. A replay consumes the
	// already checked snapshot, not another slot in the live journal.
	if !restoring && !d.settlementRoom() {
		return "", false, bookConflict("保留交易交接容量，本次结算未写入")
	}
	lines := 1
	if q.Revision == 0 {
		lines += len(cut.parcels)
	}
	out, err := b.exchange(input.String(), lines)
	if err != nil || out.String() != want.String() {
		b.freeze()
		return "", false, errHandoff
	}
	b.check = &next
	b.marks = adjustments
	if q.Revision > 0 {
		for k, quote := range b.quotes {
			if quote.market == q.Market {
				delete(b.quotes, k)
			}
		}
	}
	if b.closings == nil {
		b.closings = map[string]deskClosing{}
	}
	b.closings[q.Market] = cut
	b.ownerVersion = version
	if out.cut != b.expectedCut(version) {
		b.freeze()
		return "", false, errHandoff
	}
	if _, err := d.checkpoint(b, q.Currency, false); err != nil {
		b.freeze()
		return "", false, errHandoff
	}
	if q.Revision == 0 {
		return cut.digest, false, nil
	}
	return cut.applied, false, nil
}

func (p fillParcel) gain(value int64) int64 {
	delta := value - p.value
	if p.key.short {
		delta = -delta
	}
	return delta * int64(p.lots)
}

// The native owner releases margin before crediting P&L. A subsequent
// loss must not conceal an overflow in the first operation.
func markCash(balance, delta, pnl int64) (int64, bool) {
	interim, ok := checkedCash(balance, -delta)
	if !ok {
		return 0, false
	}
	return checkedCash(interim, pnl)
}
