package main

import (
	"context"
	"os"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/marketwire"
)

func TestMarketRegisteredWindow(t *testing.T) {
	parent, cancel := context.WithCancel(t.Context())
	cancel()
	for _, tc := range []struct {
		step    string
		lookup  bool
		seconds int
	}{
		{"settle", false, 20}, {"settle", true, 8}, {"roll", false, 8}, {"publish", false, 8}, {"revise", false, 8}, {"cutoff", false, 8},
	} {
		q := marketwire.Request{Key: marketwire.Key{Action: tc.step}, Lookup: tc.lookup}
		want := time.Duration(tc.seconds) * time.Second
		begin := time.Now()
		ctx, stop := registeredContext(parent, q)
		end, ok := ctx.Deadline()
		if !ok || ctx.Err() != nil || q.ResponseWindow() != want || end.Before(begin.Add(want+4*time.Second)) || end.After(time.Now().Add(want+4*time.Second)) {
			t.Errorf("unexpected registered window for %s lookup=%t: %v", tc.step, tc.lookup, end.Sub(begin))
		}
		stop()
	}
}

func TestMarketIntentRecovery(t *testing.T) {
	ctx := t.Context()
	db := testDB(t)
	startScheduleBridge(t)
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	checker := dailyReviewer(t, &a)
	seedDaily(t, db, &a, &checker)
	const m = "DCE"
	const day = "2026-12-24"
	manual := pointPlan{Mode: "manual"}
	p := dayPlan{pointPlan{Mode: "timed", Clock: "09:00"}, manual, manual, pointPlan{Mode: "immediate"}}
	apply := func(d string, enabled bool, base string, status int) string {
		t.Helper()
		a.call("POST", "market-schedule/plans", dailyBody(t, &a, m, d, "daily", base, enabled, p), status)
		if status != 200 {
			return ""
		}
		snapshot := scheduleRead(&a, m)
		for _, v := range snapshot.Versions {
			if v.State == "pending" {
				checker.call("POST", "market-schedule/plans/"+v.ID+"/review", rollApprove, 200)
				return v.ID
			}
		}
		t.Fatal("no proposal")
		return ""
	}
	v := apply(day, true, "", 200)
	apply(day, true, "", 409)
	run := scheduleRead(&a, m).Runs[0]
	action := func(c *clientFixture, step string, status int) {
		t.Helper()
		c.call("POST", "market-schedule/runs/"+run.ID+"/action", bulkBody(t, map[string]string{"action": step, "reason": "查证执行回执"}), status)
	}
	at := time.Date(2026, 12, 24, 2, 0, 0, 0, time.UTC)
	tick := func() {
		t.Helper()
		if err := tickMarket(ctx, db, m, at); err != nil {
			t.Fatal(err)
		}
	}
	latest := func() clockRun {
		t.Helper()
		for _, r := range scheduleRead(&a, m).Runs {
			if r.ID == run.ID {
				return r
			}
		}
		t.Fatal("missing day")
		return clockRun{}
	}
	// Multiple workers racing for one command can create only one receipt.
	var wg sync.WaitGroup
	for range 6 {
		wg.Go(func() {
			if err := tickMarket(ctx, db, m, at); err != nil {
				t.Error(err)
			}
		})
	}
	wg.Wait()
	if r := latest(); r.Steps["cutoff"] != "done" || r.Version != v {
		t.Fatal(r)
	}
	if _, e := db.Exec(ctx, `INSERT INTO manager_ops_calendar(market,day,state,daytype,note) VALUES('DCE','2026-12-29','open','special','测试')`); e != nil {
		t.Fatal(e)
	}
	apply("2026-12-28", false, v, 200)
	action(&a, "settle", 200)
	// Commit the intent and let the owner apply it, then lose the response
	// before the management database has recorded the outcome.
	lose := func(step string) marketwire.Receipt {
		t.Helper()
		var cmd marketCommand
		if err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
			var err error
			cmd, err = claimMarket(ctx, tx, m, at, true)
			return err
		}); err != nil || cmd.request.Action != step || cmd.request.Lookup {
			t.Fatal("unexpected claim", cmd, err)
		}
		res, err := marketwire.Send(ctx, os.Getenv("MANAGER_MARKET_SOCKET"), cmd.request)
		if err != nil || !res.Confirms(cmd.request.Key) {
			t.Fatal("simulation did not execute", res, err)
		}
		tick()
		if latest().Steps[step] != "running" {
			t.Fatal("in-flight step not preserved")
		}
		if _, err = db.Exec(ctx, `UPDATE manager_market_intents SET started_at=clock_timestamp()-interval '1 minute' WHERE nonce=$1::text::uuid`, cmd.request.Nonce); err != nil {
			t.Fatal(err)
		}
		tick()
		if latest().Steps[step] != "frozen" {
			t.Fatal("unconfirmed intent did not freeze")
		}
		tick()
		if latest().Steps[step] != "frozen" {
			t.Fatal("automatic replay")
		}
		return res
	}
	paid := lose("settle")
	action(&a, "settle", 409)
	action(&a, "roll", 200)
	tick()
	rolled := latest()
	if rolled.ActiveDay != "2026-12-25" || rolled.Steps["roll"] != "done" {
		t.Fatal("frozen settlement blocked roll", rolled)
	}
	action(&a, "resolve", 200)
	tick()
	r := latest()
	if r.Evidence != paid.Evidence || r.ActiveDay != rolled.ActiveDay || r.Fills != rolled.Fills || !r.At["settle"].Equal(paid.At) {
		t.Fatal("late receipt rewound owner", r)
	}
	action(&checker, "approve", 200)
	delivered := lose("publish")
	action(&a, "publish", 409)
	action(&a, "resolve", 200)
	tick()
	r = latest()
	if r.Steps["publish"] != "done" || !r.At["publish"].Equal(delivered.At) {
		t.Fatal("missing initial publication", r)
	}
	var n int
	if err := db.QueryRow(ctx, "SELECT count(*) FROM manager_market_intents WHERE response IS NOT NULL").Scan(&n); err != nil || n != 4 {
		t.Fatal("expected exactly four confirmed intents", n, err)
	}
	if err := runMarketsAt(ctx, db, at.AddDate(0, 0, 1)); err != nil {
		t.Fatal(err)
	}
	next := scheduleRead(&a, m).Runs[0]
	if next.Day != "2026-12-25" || next.Version != v || next.Steps["cutoff"] != "done" {
		t.Fatal("future suspension affected prior day", next)
	}
	run = next
	action(&a, "roll", 200)
	switched := lose("roll")
	reason := latest().Detail
	action(&a, "roll", 409)
	action(&a, "settle", 200)
	if reason == "" || latest().Detail != reason {
		t.Fatal("unresolved roll lost its reason while queuing settlement")
	}
	// A preflight failure is independent of the unknown rollover result.
	setZone := func(zone string) {
		t.Helper()
		if _, err := db.Exec(ctx, "UPDATE manager_ops_exchange SET timezone=$1 WHERE code=$2", zone, m); err != nil {
			t.Fatal(err)
		}
	}
	setZone("UTC")
	tick()
	waiting := latest()
	if waiting.Steps["settle"] != "waiting" || waiting.Steps["roll"] != "frozen" || waiting.Detail != reason ||
		waiting.Deferred != "日历或市场时区已变化" {
		t.Fatal("deferred settlement displaced the rollover warning", waiting.Steps, waiting.Detail)
	}
	// Repeat the same preflight as a scheduled worker would. No duplicate
	// audit or execution intent is allowed while the calendar is invalid.
	if err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		cmd, err := claimStep(ctx, tx, waiting, "settle")
		if cmd.id != "" {
			t.Error("dispatched despite timezone mismatch")
		}
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if err := db.QueryRow(ctx, `SELECT count(*) FROM manager_audit WHERE target=$1
		AND action='暂缓分市场调度 settle' AND reason='日历或市场时区已变化'`, run.target()).Scan(&n); err != nil || n != 1 {
		t.Fatal("missing settlement deferral audit", n, err)
	}
	setZone(run.Zone)
	action(&a, "settle", 200)
	tick()
	newer := latest()
	if newer.Steps["roll"] != "frozen" || newer.Steps["settle"] != "done" ||
		newer.Detail != reason || newer.Deferred != "" || !newer.OwnerAt.After(switched.At) {
		t.Fatal("settlement must leave the earlier roll frozen with its reason", newer)
	}
	action(&a, "resolve", 200)
	tick()
	recovered := latest()
	if recovered.Steps["roll"] != "done" || recovered.Detail != "" || !recovered.At["roll"].Equal(switched.At) ||
		!recovered.OwnerAt.Equal(newer.OwnerAt) || recovered.Fills != newer.Fills || recovered.Available != newer.Available ||
		recovered.ActiveVersion != newer.ActiveVersion || recovered.ActiveDay != newer.ActiveDay {
		t.Fatal("late roll receipt rewound the newer settlement", recovered)
	}
	var matched int
	if err := db.QueryRow(ctx, `SELECT count(*),count(*) FILTER (WHERE nonce=$2::text::uuid AND response IS NOT NULL)
		FROM manager_market_intents WHERE run=$1::text::bigint AND step='roll'`, run.ID, switched.Nonce).Scan(&n, &matched); err != nil || n != 1 || matched != 1 {
		t.Fatal("expected the original roll receipt", n, matched, err)
	}
	if r = scheduleRead(&a, m).Runs[0]; r.Day != "2026-12-25" || r.ActiveDay != "2026-12-28" {
		t.Fatal("suspension skipped", r)
	}
}

func TestMarketReceiptIdentityAndOrder(t *testing.T) {
	key := marketwire.Key{Market: "CFFEX", Day: "2026-12-24", Next: "2026-12-25", Version: "2", Action: "publish", Nonce: "0b8ac8da-7788-4e61-98ba-deb7b0a2e16a"}
	key.Current = marketwire.Terms{Version: "12", Day: key.Day, Account: "8001001", Contract: "IF2701", Currency: "CNY", Digits: 2, TickCoefficient: 1, Multiplier: 300, Opening: 100000000, FillTicks: 99, MarkTicks: 99, RiskMargin: 100, Numerator: 100, Denominator: 1, CloseToday: "-", CloseYesterday: "-", Rounding: "half_up"}
	key.Following = key.Current
	key.Following.Version, key.Following.Day, key.Following.Numerator, key.Following.MarkTicks = "13", key.Next, 0, 0
	res := marketwire.Receipt{Key: key, ActiveVersion: "13", Generation: "9", Fills: "100", ActiveDay: key.Next, At: time.Now(), Code: "applied", Evidence: "first=8|cutoff=9|segments=2|lots=12|fee_cents=24|margin_cents=1200|mark_ticks=99|opening=100000000|prior_lots=0|prior_ticks=0|opened=12|close_today=0|close_yesterday=0|closed_pnl=0|mtm_pnl=0|balance=99999976|settled_available=99998776|position=12"}
	key.Expected, key.RequireCarry = res.Evidence, true
	res.Key = key
	res.Available = 99998776 - 8900
	res.Carry = "base=99998776|settled_lots=12|tail_lots=88|tail_held=1|tail_fee=0|tail_margin=8800|tail_frozen=100|tail_frozen_fee=0|carried=12|live_position=100|book_revision=0|tail_position=88"
	for _, part := range []string{"base=99998776", "tail_lots=88", "tail_margin=8800", "live_position=100", "carried=12", "tail_frozen=100", "tail_position=88"} {
		bad := res
		bad.Carry = strings.Replace(res.Carry, part, part+"1", 1)
		if bad.Confirms(key) {
			t.Fatal("accepted inconsistent owner state", part)
		}
	}
	bad := res
	bad.Carry = ""
	if bad.Confirms(key) {
		t.Fatal("missing owner state")
	}
	legacy := bad
	legacy.RequireCarry, legacy.Expected = false, ""
	if !legacy.Confirms(legacy.Key) || legacy.Confirms(key) || (marketwire.Request{Key: legacy.Key, Lookup: true}).Valid() {
		t.Fatal("archived publication must remain read-only")
	}
	q := marketwire.Request{Key: key}
	if !q.Valid() {
		t.Fatal("valid approved settlement")
	}
	q.Expected += " extra"
	if q.Valid() {
		t.Fatal("accepted malformed approval")
	}
	if !key.Valid() || !res.Confirms(key) {
		t.Fatal("invalid test receipt")
	}
	for i := range 7 {
		copy := res
		switch i {
		case 0:
			copy.Market = "DCE"
		case 1:
			copy.Day = key.Next
		case 2:
			copy.Version = "7"
		case 3:
			copy.Generation = "7"
		case 4:
			copy.Nonce = ""
		case 5:
			copy.Evidence = ""
		case 6:
			copy.Code = "frozen"
		}
		if copy.Confirms(key) {
			t.Fatal("accepted unrelated receipt", i)
		}
	}
	var runs []clockRun
	for i := range 3 {
		runs = append(runs, clockRun{Rates: &dailyRates{}, ID: strconv.Itoa(i), Plan: dayPlan{Publish: pointPlan{Mode: "immediate"}}, Evidence: "proof", Reviewer: "check", Steps: map[string]string{"cutoff": "done", "roll": "done", "settle": "done", "publish": "waiting"}})
	}
	runs = append(runs, clockRun{Rates: &dailyRates{}, ID: "3", Steps: map[string]string{"cutoff": "queued"}})
	opts := marketCandidates(runs, time.Now())
	if len(opts) != 1 || opts[0].run.ID != "0" || opts[0].step != "publish" {
		t.Fatal("capacity or FIFO", opts)
	}
	runs[0].Steps["publish"] = "done"
	opts = marketCandidates(runs, time.Now())
	if len(opts) != 2 || opts[0].step != "cutoff" || opts[1].run.ID != "1" {
		t.Fatal("prior posting cannot follow blocked cutoff", opts)
	}
}
