package main

import (
	"context"
	"errors"
	"log"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"gtrader/manager/internal/marketwire"
)

// The independent trading simulation never imports positions, balances or
// fills from the portfolio simulator. Only its reviewed economic terms apply.
type deskTarget struct {
	command deskSettlement
	digits  int
	parcels dayInventory
	source  string
}

func (d *traderDesk) markTargets() []deskTarget {
	if !d.mu.TryLock() {
		return nil
	}
	defer d.mu.Unlock()
	if d.sealed || d.journal == nil {
		return nil
	}
	var targets []deskTarget
	for key, b := range d.books {
		if b.frozen || b.stopped() || !b.retainProof || b.check == nil {
			continue
		}
		open := map[string]dayInventory{}
		for _, lot := range b.check.inventory {
			if _, ok := b.closings[lot.market]; !ok && lot.lots > 0 {
				open[lot.market] = append(open[lot.market], lot)
			}
		}
		for market, lots := range open {
			targets = append(targets, deskTarget{command: deskSettlement{Epoch: d.epoch, Master: key[0], Currency: key[1], Market: market, Day: tradeDay, OwnerCut: b.ownerVersion}, digits: b.digits, parcels: lots})
		}
		for _, cut := range b.closings {
			if len(cut.parcels) == 0 {
				continue
			}
			q := cut.boundary
			q.CutDigest, q.Revision = cut.digest, cut.revision+1
			// The original slice is immutable after the cutoff.
			targets = append(targets, deskTarget{q, b.digits, cut.parcels, cut.source})
		}
	}
	return targets
}

type approvedBinding struct {
	stream, run, version string
	calendar             int64
	cutoff               marketwire.Receipt
	published, reviewed  bool
}

func (t deskTarget) binding(ctx context.Context, tx pgx.Tx, k inventoryKey) (approvedBinding, error) {
	var v approvedBinding
	q := t.command
	err := tx.QueryRow(ctx, `SELECT p.stream,r.id::text,c.version,i.response,r.data#>>'{steps,publish}'='done',coalesce(r.data->>'reviewer','')<>'',
 coalesce((SELECT max(e.version) FROM manager_revision_entries e WHERE e.run=r.id),1)::text
 FROM manager_portfolio p JOIN manager_close_routes o USING(stream)
 JOIN manager_counter_accounts a ON a.code=o.counter AND (a.vendor,a.broker,a.external)=(o.vendor,o.broker,o.external)
 JOIN manager_ops_calendar c ON c.market=p.market AND c.day=$1::date AND c.state='open'
 JOIN manager_market_runs r ON r.market=p.stream AND r.day=c.day AND NOT r.superseded
 JOIN manager_market_versions v ON v.id=r.version AND v.market=r.market AND v.reviewer<>'' AND v.enabled
 JOIN manager_market_intents i ON i.run=r.id AND i.step='cutoff' AND i.response->>'Nonce'=i.nonce::text AND i.response->>'Version'=r.version::text
 WHERE p.market=$2 AND p.currency=$3 AND o.master=$4 AND p.account_id=$5 AND p.contract=$6
 AND o.counter=$7 AND a.version=$8 AND r.data#>>'{steps,cutoff}'='done'`, q.Day, q.Market, q.Currency, q.Master, k.account, k.contract, k.counter, k.version).Scan(&v.stream, &v.run, &v.calendar, &v.cutoff, &v.published, &v.reviewed, &v.version)
	if err != nil {
		return v, err
	}
	r := v.cutoff
	if v.calendar <= 0 || !r.Confirms(r.Key) || r.Market != v.stream || r.Action != "cutoff" || r.Day != q.Day || r.Current.Account != k.account || r.Current.Contract != k.contract || r.Current.Currency != q.Currency || r.Current.Multiplier != k.multiplier || r.Current.Digits != t.digits {
		return v, errHandoff
	}
	return v, nil
}

func (t deskTarget) mark(lot fillParcel, c dailyCard) (deskMark, error) {
	k, s, q := lot.key, c.Snapshot, t.command
	if s.Ownership == nil || s.Ownership.Master != q.Master || s.Ownership.Counter != k.counter || s.Account != k.account || s.Contract != k.contract || s.Day != q.Day || s.Market != q.Market || s.Currency != q.Currency || s.Multiplier != k.multiplier || s.Digits != t.digits || lot.market != q.Market {
		return deskMark{}, errHandoff
	}
	in := c.overnight(c.View.Mark)
	if k.short {
		in.Side = "short"
	}
	if k.purpose != "speculation" {
		in.Hedge = k.purpose
	}
	margin, err := s.marginPerLot(in)
	if err != nil {
		return deskMark{}, err
	}
	margin.Mul(margin, scaleMinor(t.digits))
	var r familyDecision
	r.Quote.Multiplier, r.Quote.Digits = s.Multiplier, s.Digits
	value := (familyOrder{Price: c.View.Mark, Lots: lot.lots}).unitValue(r)
	if value <= 0 || !margin.IsInt() || !margin.Num().IsInt64() || margin.Sign() <= 0 {
		return deskMark{}, errHandoff
	}
	return deskMark{value, margin.Num().Int64(), lot.gain(value)}, nil
}

// Use one repeatable read for all accounts and contracts. Commit the read
// before trying the owner. No transaction or database wait spans admission.
func (d *traderDesk) syncMarks(ctx context.Context, db *pgxpool.Pool, t deskTarget) error {
	q := t.command
	if len(t.parcels) == 0 || len(t.parcels) > 1024 {
		return errHandoff
	}
	date, err := strconv.ParseUint(strings.ReplaceAll(q.Day, "-", ""), 10, 64)
	if err != nil {
		return err
	}
	err = pgx.BeginTxFunc(ctx, db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		seen := map[inventoryKey]approvedBinding{}
		histories := map[string]*ledgerHistory{}
		var versions [][3]string
		var sources []string
		for _, lot := range t.parcels {
			k := lot.key
			v, ok := seen[k]
			if !ok {
				var e error
				v, e = t.binding(ctx, tx, k)
				if e != nil {
					return e
				}
				seen[k] = v
				versions = append(versions, [3]string{v.stream, v.run, v.version})
			}
			if q.Revision == 0 {
				// A late startup cannot turn a published portfolio into a new cutoff.
				if v.published || v.reviewed {
					return errHandoff
				}
				q.Calendar, q.CalendarVersion = date, uint64(v.calendar)
				continue
			}
			if q.Calendar != date || q.CalendarVersion != uint64(v.calendar) {
				return errHandoff
			}
			if !v.published || !v.reviewed {
				return pgx.ErrNoRows
			}
		}
		if q.Revision == 0 {
			return nil
		}
		// Versions are append-only. An unchanged vector may skip work, but can
		// never authorize a new publication without the complete receipts.
		vector, e := fundDigest(versions)
		if e != nil {
			return e
		}
		if len(t.source) == 128 && strings.HasPrefix(t.source, vector) {
			q.Source = t.source
			return nil
		}
		for _, lot := range t.parcels {
			v := seen[lot.key]
			h := histories[v.stream]
			if h == nil {
				h = &ledgerHistory{Stream: v.stream, Day: q.Day}
				if e := verifiedHistory(ctx, tx, h); e != nil {
					return e
				}
				if strconv.Itoa(len(h.Items)) != v.version || h.Run != v.run || h.original.Current != v.cutoff.Current || h.original.Following != v.cutoff.Following || h.original.Generation != v.cutoff.Generation || h.original.Version != v.cutoff.Version {
					return errHandoff
				}
				histories[v.stream] = h
				sources = append(sources, h.Snapshot)
			}
			m, e := t.mark(lot, h.verified)
			if e != nil {
				return e
			}
			q.Marks = append(q.Marks, m)
		}
		digest, e := fundDigest(sources, q.Marks)
		if e != nil {
			return e
		}
		q.Source = vector + digest
		return nil
	})
	if err != nil {
		return err
	}
	// Read transactions have ended. Only serialize settlement readers here.
	// Normal admissions never wait on this mutex.
	d.markApply.Lock()
	defer d.markApply.Unlock()
	if ctx.Err() != nil {
		return ctx.Err()
	}
	if q.Revision > 0 && q.Source == t.source {
		return nil
	}
	_, err = d.postSettlement(q)
	return err
}

const markReaders = 2

func (d *traderDesk) watchMarks(ctx context.Context, db *pgxpool.Pool) error {
	return scanMarkMarkets(ctx, d.markTargets(), func(read context.Context, target deskTarget) error {
		return d.syncMarks(read, db, target)
	})
}

// Group before dispatch so one slow market cannot occupy both readers.
// The caller holds the runtime cut guard until all started work has exited.
func scanMarkMarkets(ctx context.Context, targets []deskTarget, run func(context.Context, deskTarget) error) error {
	groups := map[string][]deskTarget{}
	var markets []string
	for _, target := range targets {
		market := target.command.Market
		if len(groups[market]) == 0 {
			markets = append(markets, market)
		}
		groups[market] = append(groups[market], target)
	}
	jobs := make(chan []deskTarget, len(markets))
	for _, market := range markets {
		jobs <- groups[market]
	}
	close(jobs)
	var wg sync.WaitGroup
	for range min(markReaders, len(markets)) {
		wg.Go(func() {
			for group := range jobs {
				for _, target := range group {
					if ctx.Err() != nil {
						return
					}
					read, cancel := context.WithTimeout(ctx, 4*time.Second)
					err := run(read, target)
					cancel()
					if err != nil && !errors.Is(err, pgx.ErrNoRows) && ctx.Err() == nil {
						log.Printf("模拟交易员结算待核对 market=%s day=%s type=%T", target.command.Market, target.command.Day, err)
					}
				}
			}
		})
	}
	wg.Wait()
	return ctx.Err()
}
