package main

import (
	"context"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

func TestTraderUnresolvedDay(t *testing.T) {
	for _, delta := range []int{-1, 1} {
		name := "prior"
		if delta > 0 {
			name = "future"
		}
		t.Run(name, func(t *testing.T) {
			f, q := familyFixture(t)
			sign := approveSplitTrader(t, &f.admin, &f.reviewer, q.Account)
			ctx := t.Context()
			if _, err := f.db.Exec(ctx, "INSERT INTO manager_trader_desks(day,epoch) VALUES($1::date+$2::integer,'original')", tradeDay, delta); err != nil {
				t.Fatal(err)
			}
			// An abandoned owner has no image. A different day's sealed image must
			// also remain untouched, even when the payload cannot be replayed.
			if delta < 0 {
				if _, err := f.db.Exec(ctx, "INSERT INTO manager_trader_handoff(epoch,payload,digest,event_count,row_count,order_count) VALUES('original','x',repeat('d',32)::bytea,1,1,1)"); err != nil {
					t.Fatal(err)
				}
			}
			d := newTraderDesk(accounts{f.db})
			if err := d.resume(ctx); err != nil {
				t.Fatal(err)
			}
			c := clientFixture{t: t, r: routerWithDesk(f.db, &sessions{db: f.db}, "", d)}
			c.call("POST", "trader/login", sign(), 409)
			f.admin.r = c.r
			f.admin.call("GET", "mandates/trading-book?day="+tradeDay+"&account="+q.Account, "", 409)
			var ok bool
			err := f.db.QueryRow(ctx, `SELECT count(*)=1 AND bool_and(epoch='original' AND day=$1::date+$2::integer)
     AND NOT EXISTS(SELECT FROM manager_trader_sessions)
     AND (SELECT count(*) FROM manager_trader_handoff)=CASE WHEN $2::integer<0 THEN 1 ELSE 0 END
     FROM manager_trader_desks`, tradeDay, delta).Scan(&ok)
			if err != nil || !ok {
				t.Fatal("changed binding, handoff or sessions", err)
			}
		})
	}
}

// Hold both prospective owners at the first write until each has seen
// the empty desk. The losing process must observe the committed winner.
func TestTraderConcurrentDayBinding(t *testing.T) {
	db := testDB(t)
	ctx, cancel := context.WithTimeout(t.Context(), 10*time.Second)
	defer cancel()
	gate, err := db.Begin(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer gate.Rollback(t.Context())
	if _, err = gate.Exec(ctx, "LOCK TABLE manager_trader_desks IN SHARE MODE"); err != nil {
		t.Fatal(err)
	}
	done := make(chan error, 2)
	for _, day := range []string{"2026-12-25", "2026-12-28"} {
		go func() {
			done <- pgx.BeginTxFunc(ctx, db, pgx.TxOptions{IsoLevel: pgx.ReadCommitted}, func(tx pgx.Tx) error {
				return bindTraderDay(ctx, tx, day, "owner-"+day)
			})
		}()
	}
	for {
		var waiting int
		if err = gate.QueryRow(ctx, `SELECT count(DISTINCT pid) FROM pg_locks WHERE relation='manager_trader_desks'::regclass AND NOT granted AND database=(SELECT oid FROM pg_database WHERE datname=current_database())`).Scan(&waiting); err != nil {
			t.Fatal(err)
		}
		if waiting == 2 {
			break
		}
		time.Sleep(5 * time.Millisecond)
	}
	if err = gate.Commit(ctx); err != nil {
		t.Fatal(err)
	}
	a, b := <-done, <-done
	if !(a == nil && b == errDeskConflict || b == nil && a == errDeskConflict) {
		t.Fatalf("expected exactly one binding, got %v, %v", a, b)
	}
	var count int
	if err = db.QueryRow(ctx, "SELECT count(*) FROM manager_trader_desks").Scan(&count); err != nil || count != 1 {
		t.Fatal(count, err)
	}
}

// An older release could bind multiple dates. Even a valid same-day
// image must survive startup unchanged until the conflicting owner is resolved.
func TestTraderMixedDayHandoff(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	d := newTraderDesk(accounts{db})
	if err := d.resume(ctx); err != nil {
		t.Fatal(err)
	}
	if _, err := db.Exec(ctx, "INSERT INTO manager_trader_desks(day,epoch) VALUES($1::date,$2),($1::date-1,'old')", tradeDay, d.epoch); err != nil {
		t.Fatal(err)
	}
	if err := d.seal(ctx); err != nil {
		t.Fatal(err)
	}
	next := newTraderDesk(accounts{db})
	if err := next.resume(ctx); err != errDeskConflict {
		t.Fatal("mixed desk history", err)
	}
	var kept bool
	if err := db.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_trader_handoff WHERE epoch=$1)", d.epoch).Scan(&kept); err != nil || !kept {
		t.Fatal("lost handoff", err)
	}
}
