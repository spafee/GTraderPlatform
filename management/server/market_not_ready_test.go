package main

import (
	"os"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/marketwire"
)

func TestMarketNotReadyReceiptRecovery(t *testing.T) {
	testMarketNotReady(t, "publish")
}

func TestMarketPendingOrderSettlementRecovery(t *testing.T) {
	source := os.Getenv("MANAGER_MARKET_PENDING_FIXTURE")
	if source == "" {
		t.Skip("set MANAGER_MARKET_PENDING_FIXTURE for the unresolved order simulator")
	}
	t.Setenv("MANAGER_MARKET_SOURCE", source)
	testMarketNotReady(t, "settle")
}

// Only the first segment has a working order. Every fill on the successor
// consumes its own tariff. The remainder must still cover the old reservation.
func checkPendingExposure(t *testing.T, run clockRun, key marketwire.Key) int64 {
	t.Helper()
	old, oldOK := key.Current.Reservation()
	next, nextOK := key.Following.Reservation()
	fills, err := strconv.ParseInt(run.Fills, 10, 64)
	if err != nil || fills <= 0 || !oldOK || !nextOK || old == next || run.ActiveVersion != key.Following.Version {
		t.Fatal("expected successor fills and distinct rates", run, old, next, err)
	}
	want := minorDisplay(key.Current.Opening-old-fills*next, key.Current.Digits)
	if run.Available != want {
		t.Fatalf("old reservation missing or repriced: available %s, want %s for %d fills", run.Available, want, fills)
	}
	t.Logf("active day %s: old reservation %d minor units, %d successor fills at %d, available %s", run.ActiveDay, old, fills, next, run.Available)
	return fills
}

func testMarketNotReady(t *testing.T, step string) {
	t.Helper()
	ctx := t.Context()
	db := testDB(t)
	startScheduleBridge(t)
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	checker := dailyReviewer(t, &a)
	seedDaily(t, db, &a, &checker)
	const m = "DCE"
	manual := pointPlan{Mode: "manual"}
	p := dayPlan{manual, manual, manual, manual}
	a.call("POST", "market-schedule/plans", dailyBody(t, &a, m, "2026-12-24", "daily", "", true, p), 200)
	v := scheduleRead(&a, m).Versions[0]
	checker.call("POST", "market-schedule/plans/"+v.ID+"/review", rollApprove, 200)
	id := scheduleRead(&a, m).Runs[0].ID
	at := time.Date(2026, 12, 24, 2, 0, 0, 0, time.UTC)
	current := func() clockRun {
		t.Helper()
		for _, r := range scheduleRead(&a, m).Runs {
			if r.ID == id {
				return r
			}
		}
		t.Fatal("missing original batch", id)
		return clockRun{}
	}
	action := func(c *clientFixture, step string, status int) {
		t.Helper()
		c.call("POST", "market-schedule/runs/"+id+"/action", bulkBody(t, map[string]string{"action": step, "reason": "核对原回执"}), status)
	}
	tick := func() {
		t.Helper()
		if err := tickMarket(ctx, db, m, at); err != nil {
			t.Fatal(err)
		}
	}
	action(&a, "cutoff", 200)
	tick()
	if step == "publish" {
		action(&a, "settle", 200)
		tick()
		action(&checker, "approve", 200)
	}
	before := current()
	action(&a, step, 200)
	claim := func(lookup bool) marketCommand {
		t.Helper()
		var cmd marketCommand
		err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
			var err error
			cmd, err = claimMarket(ctx, tx, m, at, true)
			return err
		})
		if err != nil || cmd.id != id || cmd.request.Action != step || cmd.request.Lookup != lookup {
			t.Fatal("unexpected claim", cmd, err)
		}
		return cmd
	}
	first := claim(false)

	if step == "publish" {
		// A second private simulator has the same cutoff but no settlement
		// ticket. The settlement case keeps its original owner throughout.
		startScheduleBridge(t)
		cut := first.request
		cut.Expected, cut.RequireCarry = "", false
		cut.Action, cut.Nonce = "cutoff", "806714e2-c65a-42a3-8529-4ea730f66352"
		if r, err := marketwire.Send(ctx, os.Getenv("MANAGER_MARKET_SOCKET"), cut); err != nil || !r.Confirms(cut.Key) || r.Generation != before.Generation {
			t.Fatal("failed to prepare cutoff-only owner", r, err)
		}
	}
	socket := os.Getenv("MANAGER_MARKET_SOCKET")
	original, err := marketwire.Send(ctx, socket, first.request)
	if err != nil || original.Key != first.request.Key || original.Code != "not_ready" || original.At.IsZero() ||
		original.Generation != before.Generation || original.ActiveDay != original.Day || original.Confirms(first.request.Key) {
		t.Fatal("expected negative receipt", original, err)
	}
	// Lose the response before confirmation, then expire the single intent.
	if _, err = db.Exec(ctx, `UPDATE manager_market_intents SET started_at=clock_timestamp()-interval '1 minute' WHERE nonce=$1::text::uuid`, original.Nonce); err != nil {
		t.Fatal(err)
	}
	tick()
	if run := current(); run.Steps[step] != "frozen" {
		t.Fatal("lost receipt did not freeze", run)
	}
	action(&a, step, 409)
	action(&a, "resolve", 200)
	cmd := claim(true)
	if cmd.request.Key != original.Key {
		t.Fatal("lookup changed intent", cmd.request.Key)
	}
	got, err := marketwire.Send(ctx, socket, cmd.request)
	if err != nil || got != original {
		t.Fatal("lookup did not return the original negative receipt", got, err)
	}
	if err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error { return confirmMarket(ctx, tx, cmd, got, false) }); err != nil {
		t.Fatal(err)
	}
	checkFrozen := func() {
		t.Helper()
		run := current()
		if run.Steps[step] != "frozen" || !strings.Contains(run.Detail, "not_ready") || !run.At[step].IsZero() ||
			run.Evidence != before.Evidence || run.ActiveVersion != before.ActiveVersion || run.ActiveDay != before.ActiveDay ||
			run.Available != before.Available || run.Fills != before.Fills || !run.OwnerAt.Equal(before.OwnerAt) {
			t.Fatal("negative receipt changed owner or confirmed a step", run)
		}
		if step == "settle" && (run.Statement != nil || run.Evidence != "" || run.Reviewer != "") {
			t.Fatal("pending order produced a settlement", run)
		}
		var intents, same, confirmed, closings int
		err := db.QueryRow(ctx, `SELECT count(*),count(*) FILTER(WHERE step=$3 AND nonce=$2::text::uuid),count(response),
 (SELECT count(*) FROM manager_daily_closings WHERE run=$1::text::bigint)
 FROM manager_market_intents WHERE run=$1::text::bigint AND step IN ($3,'publish')`, id, original.Nonce, step).Scan(&intents, &same, &confirmed, &closings)
		if err != nil || intents != 1 || same != 1 || confirmed != 0 || closings != 0 {
			t.Fatal("unexpected intent or closing", intents, same, confirmed, closings, err)
		}
	}
	checkFrozen()
	action(&a, step, 409)
	if step == "settle" {
		action(&checker, "approve", 409)
		action(&a, "publish", 409)
		fills := checkPendingExposure(t, before, original.Key)
		action(&a, "roll", 200)
		tick()
		before = current()
		if before.Steps["roll"] != "done" || before.ActiveDay != original.Next || before.Steps["settle"] != "frozen" ||
			checkPendingExposure(t, before, original.Key) <= fills {
			t.Fatal("roll lost the freeze or stopped successor fills", before)
		}
	}
	action(&a, "resolve", 200)
	tick()
	tick()
	checkFrozen()
}
