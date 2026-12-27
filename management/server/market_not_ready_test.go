package main

import (
	"os"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/marketwire"
)

func TestMarketNotReadyReceiptRecovery(t *testing.T) {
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
	action := func(c *clientFixture, step string, status int) {
		t.Helper()
		c.call("POST", "market-schedule/runs/"+id+"/action", bulkBody(t, map[string]string{"action": step, "reason": "核对上场回执"}), status)
	}
	tick := func() {
		t.Helper()
		if err := tickMarket(ctx, db, m, at); err != nil {
			t.Fatal(err)
		}
	}
	for _, step := range []string{"cutoff", "settle"} {
		action(&a, step, 200)
		tick()
	}
	action(&checker, "approve", 200)
	approved := scheduleRead(&a, m).Runs[0]
	action(&a, "publish", 200)
	claim := func(lookup bool) marketCommand {
		t.Helper()
		var cmd marketCommand
		err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
			var err error
			cmd, err = claimMarket(ctx, tx, m, at, true)
			return err
		})
		if err != nil || cmd.id != id || cmd.request.Action != "publish" || cmd.request.Lookup != lookup {
			t.Fatal("unexpected publication claim", cmd, err)
		}
		return cmd
	}
	first := claim(false)

	// A second private simulator has the same cutoff but no settlement
	// ticket. This exercises a real not_ready without racing a worker or
	// modifying the manager's approved statement.
	startScheduleBridge(t)
	socket := os.Getenv("MANAGER_MARKET_SOCKET")
	cut := first.request
	cut.Action, cut.Nonce = "cutoff", "806714e2-c65a-42a3-8529-4ea730f66352"
	if r, err := marketwire.Send(ctx, socket, cut); err != nil || !r.Confirms(cut.Key) || r.Generation != approved.Generation {
		t.Fatal("failed to prepare cutoff-only owner", r, err)
	}
	original, err := marketwire.Send(ctx, socket, first.request)
	if err != nil || original.Key != first.request.Key || original.Code != "not_ready" || original.At.IsZero() || original.Confirms(first.request.Key) {
		t.Fatal("expected negative publication receipt", original, err)
	}
	// Lose the response before confirmation, then expire the single intent.
	if _, err = db.Exec(ctx, `UPDATE manager_market_intents SET started_at=clock_timestamp()-interval '1 minute' WHERE nonce=$1::text::uuid`, original.Nonce); err != nil {
		t.Fatal(err)
	}
	tick()
	if run := scheduleRead(&a, m).Runs[0]; run.Steps["publish"] != "frozen" {
		t.Fatal("lost publication receipt did not freeze", run)
	}
	action(&a, "publish", 409)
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
		run := scheduleRead(&a, m).Runs[0]
		if run.ID != id || run.Steps["publish"] != "frozen" || !strings.Contains(run.Detail, "not_ready") || !run.At["publish"].IsZero() ||
			run.Evidence != approved.Evidence || run.ActiveVersion != approved.ActiveVersion || run.Available != approved.Available || !run.OwnerAt.Equal(approved.OwnerAt) {
			t.Fatal("negative receipt changed owner or confirmed publication", run)
		}
		var intents, same, confirmed, closings int
		err := db.QueryRow(ctx, `SELECT count(*),count(*) FILTER(WHERE nonce=$2::text::uuid),count(response),
 (SELECT count(*) FROM manager_daily_closings WHERE run=$1::text::bigint)
 FROM manager_market_intents WHERE run=$1::text::bigint AND step='publish'`, id, original.Nonce).Scan(&intents, &same, &confirmed, &closings)
		if err != nil || intents != 1 || same != 1 || confirmed != 0 || closings != 0 {
			t.Fatal("unexpected publication or closing", intents, same, confirmed, closings, err)
		}
	}
	checkFrozen()
	action(&a, "publish", 409)
	action(&a, "resolve", 200)
	tick()
	tick()
	checkFrozen()
}
