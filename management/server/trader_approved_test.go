package main

import (
	"context"
	"sync/atomic"
	"testing"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

// Give the independent desk two lots, unlike the portfolio's continuous
// simulated fills. Neither the +128 nor the -2 ledger correction may move them.
func portfolioDesk(t *testing.T, db *pgxpool.Pool) func(int) {
	t.Helper()
	d := newTraderDesk(accounts{db})
	d.journal = &deskJournal{Version: 9, Day: tradeDay, Epoch: d.epoch}
	b := &traderBook{retainProof: true, master: "7111111", digits: 2, opening: bookBases{}, scopes: map[[2]string]bool{}, ids: map[string]int{}, check: newFamilyCheck()}
	d.books[[2]string{b.master, "CNY"}] = b
	t.Cleanup(b.freeze)
	for _, account := range []string{"7100001", "7100002"} {
		q := familyOrder{mandateProbe: mandateProbe{Account: account, Contract: "FP002701", Purpose: "speculation", Direction: "buy", Offset: "open"}, Trader: "T01", Price: "99", Lots: 1, Filled: 1, Batch: 1}
		r := familyDecision{Account: account, Master: b.master, Grant: "1", Counter: "CN01", CounterVersion: 1, Revision: 1, FundVersion: 1, available: 100000, total: 200000, margin: 3960, filledMargin: 3960, ticks: 99}
		r.Quote.Multiplier, r.Quote.Market, r.Quote.Currency, r.Quote.Digits = 5, "EX0", "CNY", 2
		b.opening[account] = bookBase{version: 1, cash: 100000}
		b.scopes[[2]string{account, q.Contract}] = true
		rows := []familyDecision{r}
		b.used++
		if err := b.apply([]familyOrder{q}, rows); err != nil || rows[0].Token == "" {
			t.Fatal("desk fill", err, rows[0].Reason)
		}
		d.orders = append(d.orders, &bookOrder{book: b, order: q, decision: rows[0]})
	}
	var old deskTarget
	d.mu.Lock()
	busy := d.markTargets()
	d.mu.Unlock()
	if busy != nil {
		t.Fatal("busy owner should defer")
	}
	return func(rev int) {
		t.Helper()
		targets := d.markTargets()
		if len(targets) != 1 {
			t.Fatal("targets", len(targets))
		}
		target := targets[0]
		if rev == 0 {
			old = target
			stale := target
			stale.parcels = append(dayInventory(nil), target.parcels...)
			stale.parcels[1].key.version++
			if d.syncMarks(t.Context(), db, stale) == nil || len(d.journal.Events) != 0 {
				t.Fatal("accepted changed counter")
			}
		}
		if rev == 1 {
			if d.syncMarks(t.Context(), db, old) == nil {
				t.Fatal("late cutoff after publication")
			}
			stale := target
			stale.command.CalendarVersion++
			if d.syncMarks(t.Context(), db, stale) == nil || len(d.journal.Events) != 1 {
				t.Fatal("accepted stale calendar")
			}
		}
		if err := d.syncMarks(t.Context(), db, target); err != nil {
			t.Fatal("desk sync", rev, err)
		}
		if err := d.watchMarks(t.Context(), db); err != nil {
			t.Fatal(err)
		}
		if len(d.journal.Events) != rev+1 || len(b.check.inventory) != 2 || b.frozen {
			t.Fatal("unverified or duplicate publication", rev, len(d.journal.Events))
		}
		t.Logf("desk revision=%d events=%d positions=%d", rev, len(d.journal.Events), len(b.check.inventory))
		if rev > 0 {
			for _, p := range b.check.inventory {
				if p.lots != 1 || p.value != 50500 || p.margin != 4040 || b.check.remaining[p.key.account] != 96960 {
					t.Fatal("wrong mark", p, b.check.remaining)
				}
			}
		}
	}
}

// Hold the first market's connection until two other markets have completed.
// A second book on that same market must not occupy the spare reader.
func TestMarketReaderIsolation(t *testing.T) {
	db, err := jobPool(t.Context(), testDB(t), markReaders)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	ctx, cancel := context.WithTimeout(t.Context(), 5*time.Second)
	defer cancel()
	var targets []deskTarget
	for _, market := range []string{"SHFE", "SHFE", "DCE", "INE"} {
		targets = append(targets, deskTarget{command: deskSettlement{Market: market}})
	}
	held := make(chan struct{})
	release := make(chan struct{})
	var shfe, others atomic.Int32
	err = scanMarkMarkets(ctx, targets, func(read context.Context, target deskTarget) error {
		c, e := db.Acquire(read)
		if e != nil {
			t.Error(e)
			return e
		}
		defer c.Release()
		if target.command.Market == "SHFE" {
			if shfe.Add(1) == 1 {
				close(held)
			}
			select {
			case <-release:
			case <-read.Done():
				t.Error("unrelated markets stalled")
				return read.Err()
			}
			if others.Load() != 2 {
				t.Error("incomplete markets")
			}
			return nil
		}
		select {
		case <-held:
		case <-read.Done():
			t.Error(read.Err())
			return read.Err()
		}
		var n int
		if e = c.QueryRow(read, "SELECT 1").Scan(&n); e != nil || n != 1 {
			t.Error("read", e)
		}
		if others.Add(1) == 2 {
			close(release)
		}
		return nil
	})
	if err != nil || shfe.Load() != 2 || others.Load() != 2 || db.Stat().AcquiredConns() != 0 {
		t.Fatal(err, shfe.Load(), others.Load(), db.Stat())
	}
	stopped, stop := context.WithCancel(t.Context())
	stop()
	if err := scanMarkMarkets(stopped, targets, func(context.Context, deskTarget) error { t.Error("read after shutdown"); return nil }); err != context.Canceled {
		t.Fatal(err)
	}
}
