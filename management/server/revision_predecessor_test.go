package main

import (
	"testing"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"gtrader/manager/internal/marketwire"
)

// Exercise the original publication path as well as the revised path
// covered by TestRevisionEndToEnd, without modifying any durable evidence.
func checkRevisionBoundary(t *testing.T, db *pgxpool.Pool, market, day string, ready bool) {
	t.Helper()
	ctx := t.Context()
	tx, err := db.BeginTx(ctx, pgx.TxOptions{AccessMode: pgx.ReadOnly, IsoLevel: pgx.RepeatableRead})
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback(ctx)
	var head revisionSource
	head.Current.Day = day
	head.Bill.Segments = 2
	if !ready {
		if err := verifyRevisionOpening(ctx, tx, market, head); err == nil {
			t.Fatal("accepted an unpublished predecessor")
		}
		return
	}
	var rec marketwire.Receipt
	if err := tx.QueryRow(ctx, `SELECT card,evidence,original->>'generation' FROM manager_effective_days WHERE market=$1 AND day=$2::date`, market, day).Scan(&head.Card, &rec.Evidence, &rec.Generation); err != nil {
		t.Fatal(err)
	}
	rec.Current = head.Card.Terms
	var ok bool
	if head.Bill, ok = rec.Settlement(); !ok {
		t.Fatal("missing current statement")
	}
	if err := verifyRevisionOpening(ctx, tx, market, head); err != nil {
		t.Fatal(err)
	}
	for _, mutate := range []func(*revisionSource){
		func(s *revisionSource) { s.Bill.Opening++ },
		func(s *revisionSource) { s.Bill.PriorLots++ },
		func(s *revisionSource) { s.Bill.PriorTicks++ },
		func(s *revisionSource) { s.Bill.First++ },
		func(s *revisionSource) { s.Bill.Segments = 1 },
		func(s *revisionSource) { s.Card.Terms.Currency = "OTHER" },
	} {
		changed := head
		mutate(&changed)
		if err := verifyRevisionOpening(ctx, tx, market, changed); err == nil {
			t.Fatal("accepted broken carry")
		}
	}
}

func TestRevisionPredecessorRateAndReceipt(t *testing.T) {
	src, first := revisionFixtureChain(t)
	_, days, err := reviseChain(src, first, 0)
	if err != nil {
		t.Fatal(err)
	}
	key := marketwire.Key{Action: "revise", Chain: marketwire.ChainID(days)}
	d := days[1]
	check := func() bool { return includesRevisionDay(key, days, d.PreviousVersion, d.Terms, d.Bill) }
	if !check() {
		t.Fatal("did not find intermediate day")
	}
	if includesRevisionDay(key, days, "", d.Terms, d.Bill) || includesRevisionDay(key, days, "wrong", d.Terms, d.Bill) {
		t.Fatal("accepted different prior tariff")
	}
	days[0].Bill.Position++
	if check() {
		t.Fatal("accepted different revision chain")
	}
}
