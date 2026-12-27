package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/marketwire"
)

func revisionSupervisor(t *testing.T, a *clientFixture) clientFixture {
	t.Helper()
	a.call("POST", "access/roles", `{"name":"更正主管","permissions":["accounts.read","funds.read","trades.read","settlement.read","rates.read","monitor.read","platform.run","settlement.republish"],"reason":"结算演练"}`, 200)
	a.call("POST", "access/groups", `{"name":"上场岗","role":"更正主管","allAccounts":true,"reason":"演练"}`, 200)
	a.call("POST", "access/users", `{"username":"supervisor","group":"上场岗","password":"Supervisor-3456","enabled":true,"reason":"演练"}`, 200)
	b := clientFixture{t: t, r: a.r}
	w := b.call("POST", "login", `{"username":"supervisor","password":"Supervisor-3456"}`, 200)
	b.cookie = w.Result().Cookies()[0]
	return b
}

func TestRevisionEndToEnd(t *testing.T) {
	ctx := t.Context()
	db := testDB(t)
	startScheduleBridge(t)
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	b := dailyReviewer(t, &a)
	sup := revisionSupervisor(t, &a)
	seedDaily(t, db, &a, &b)
	const m, d1, d2 = "SHFE", "2026-12-24", "2026-12-25"
	const path = "market-schedule/revisions"
	manual := pointPlan{Mode: "manual"}
	a.call("POST", "market-schedule/plans", dailyBody(t, &a, m, d1, "daily", "", true, dayPlan{manual, manual, manual, manual}), 200)
	b.call("POST", "market-schedule/plans/"+scheduleRead(&a, m).Versions[0].ID+"/review", rollApprove, 200)
	read := func(day string) clockRun {
		t.Helper()
		for _, r := range scheduleRead(&a, m).Runs {
			if r.Day == day {
				return r
			}
		}
		t.Fatal("missing run", day)
		return clockRun{}
	}
	step := func(day, op string) {
		t.Helper()
		run := read(day)
		a.call("POST", "market-schedule/runs/"+run.ID+"/action", bulkBody(t, map[string]string{"action": op, "reason": "演练更正"}), 200)
		lane := controlLane
		if op == "settle" {
			lane = settlementLane
		}
		if err := tickLane(ctx, db, m, time.Now(), lane); err != nil {
			t.Fatal(err)
		}
		if v := read(day); v.Steps[op] != "done" {
			t.Fatal(op, v.Detail, v.Steps)
		}
	}
	get := func(id string) revisionJob {
		t.Helper()
		var job revisionJob
		w := a.call("GET", path+"/"+id, "", 200)
		if err := json.Unmarshal(w.Body.Bytes(), &job); err != nil {
			t.Fatal(err)
		}
		return job
	}
	requests := map[string]string{}
	preview := func(day, mark string, rates bool, adjustment string) revisionJob {
		t.Helper()
		body := bulkBody(t, revisionInput{Market: m, Scope: "account", Target: "8001001", Day: day, Mark: mark, Rates: rates, Adjustment: adjustment, Reason: "更正账簿"})
		b.call("POST", path+"/preview", body, 403)
		w := a.call("POST", path+"/preview", body, 200)
		var id struct{ ID string }
		if e := json.Unmarshal(w.Body.Bytes(), &id); e != nil {
			t.Fatal(e)
		}
		requests[id.ID] = w.Header().Get("X-Request-ID")
		if get(id.ID).State != "computing" {
			t.Fatal("synchronous replay")
		}
		if err := calculatePending(ctx, db); err != nil {
			t.Fatal(err)
		}
		j := get(id.ID)
		if j.State != "preview" {
			t.Fatal(j.State, j.Detail)
		}
		return j
	}
	act := func(who *clientFixture, j revisionJob, op string, status int) {
		t.Helper()
		action := revisionAction{Action: op, Reason: "独立更正操作"}
		if op == "timed" {
			action.Action, action.Mode, action.Due = "publish", "timed", time.Now().Add(2*time.Hour).UTC().Format(time.RFC3339)
		}
		who.call("POST", path+"/"+j.ID+"/action", bulkBody(t, action), status)
	}
	approve := func(j revisionJob) {
		t.Helper()
		act(&a, j, "submit", 200)
		act(&a, j, "approve", 403)
		act(&b, j, "approve", 200)
		act(&a, j, "publish", 403)
		act(&b, j, "publish", 403)
	}
	tick := func(j revisionJob, state string) revisionJob {
		t.Helper()
		if err := tickRevision(ctx, db, j.ID); err != nil {
			t.Fatal(err)
		}
		out := get(j.ID)
		if out.State != state {
			t.Fatal(out.State, out.Detail)
		}
		return out
	}
	list := func() []revisionCurrent {
		t.Helper()
		var r struct{ Current []revisionCurrent }
		w := a.call("GET", path+"?market="+m, "", 200)
		if err := json.Unmarshal(w.Body.Bytes(), &r); err != nil {
			t.Fatal(err)
		}
		return r.Current
	}
	step(d1, "cutoff")
	step(d1, "roll")
	step(d1, "settle")
	original := read(d1)
	q := preview(d1, "101", false, "")
	if !q.Prepared || len(q.Rows) != 1 || q.Rows[0].Before.Published || q.Rows[0].Delta.HoldingPnL != "15.00" {
		t.Fatal(q)
	}
	approve(q)
	b.call("POST", "market-schedule/runs/"+original.ID+"/action", `{"action":"approve","reason":"旧单应锁定"}`, 409)
	act(&sup, q, "timed", 200)
	tick(q, "queued")
	if _, err := db.Exec(ctx, `UPDATE manager_revision_jobs SET due=clock_timestamp()-interval '1 second' WHERE id=$1::text::bigint`, q.ID); err != nil {
		t.Fatal(err)
	}
	first := tick(q, "applied")
	trace := a.call("GET", "audit/trace?requestId="+requests[q.ID], "", 200)
	var result struct {
		Items []struct {
			Command, Origin, Day string
			Received             bool
		}
	}
	if err := json.Unmarshal(trace.Body.Bytes(), &result); err != nil || len(result.Items) != 1 || !result.Items[0].Received || result.Items[0].Command != first.Nonce || result.Items[0].Origin != "revision-"+q.ID || result.Items[0].Day != d1 {
		t.Fatal(trace.Body.String())
	}
	act(&sup, q, "publish", 409)
	if first.Revision != "1" || read(d1).Steps["publish"] != "done" || list()[0].Version != "2" {
		t.Fatal(first)
	}
	// The first trade after the cutoff has already closed the carried lot.
	// Removing that lot is mathematically possible at the old cutoff but
	// must fail *before* any live owner mutation or revision increment.
	for _, invalid := range []string{"+1", "-0", "0", "01", "2.0", "-1000000001"} {
		a.call("POST", path+"/preview", bulkBody(t, revisionInput{Market: m, Scope: "market", Target: m, Day: d1, Adjustment: invalid, Reason: "调整格式校验"}), 400)
	}
	reduction := preview(d1, "", false, "-1")
	approve(reduction)
	act(&sup, reduction, "publish", 200)
	conflict := tick(reduction, "failed")
	if conflict.Nonce == "" || conflict.Revision != "" || list()[0].Version != "2" || list()[0].Adjustment != "0" {
		t.Fatal("conflicting update was not rejected", conflict)
	}
	act(&sup, reduction, "publish", 409)
	stale := preview(d1, "102", false, "")
	approve(stale)
	if err := tickLane(ctx, db, m, time.Now(), controlLane); err != nil {
		t.Fatal(err)
	}
	step(d2, "cutoff")
	step(d2, "roll")
	step(d2, "settle")
	if get(stale.ID).State != "stale" {
		t.Fatal("review froze next settlement")
	}
	second := read(d2)
	if second.Statement.Opening != q.Rows[0].After.Statement.Balance || second.Statement.ClosePnL != "-15.00" {
		t.Fatal(second.Statement)
	}
	b.call("POST", "market-schedule/runs/"+second.ID+"/action", `{"action":"approve","reason":"日结核对"}`, 200)
	step(d2, "publish")
	fee := sampleRate("fee", "account", "8001001", "0")
	fee.Fixed, fee.Start, fee.Version = "4", d1, 1
	approveDaily(t, &a, &b, []rateRule{fee})
	hist := preview(d1, "103", true, "")
	if hist.Prepared || len(hist.Rows) != 2 || hist.Rows[0].Delta.Fee != "1.84" || hist.Rows[1].Delta.Balance != "-1.84" {
		t.Fatal(hist.Rows)
	}
	approve(hist)
	act(&sup, hist, "publish", 200)
	// Simulate losing the answer after the owner applied the correction.
	var req marketwire.Request
	if err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error { var err error; req, err = claimRevision(ctx, tx, hist.ID, true); return err }); err != nil {
		t.Fatal(err)
	}
	rec, err := marketwire.Send(ctx, os.Getenv("MANAGER_MARKET_SOCKET"), req)
	if err != nil || !rec.Confirms(req.Key) {
		t.Fatal("revision owner", err, rec.Code, rec.Evidence, req.Expected)
	}
	if err = pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error { return confirmRevision(ctx, tx, req, marketwire.Receipt{}, true) }); err != nil {
		t.Fatal(err)
	}
	tick(hist, "frozen")
	act(&sup, hist, "publish", 409)
	if list()[0].Version != "1" {
		t.Fatal("unconfirmed version displayed")
	}
	act(&sup, hist, "resolve", 200)
	applied := tick(hist, "applied")
	if applied.Nonce != req.Nonce || applied.Revision != "2" || applied.ActiveDay != "2026-12-28" {
		t.Fatal(applied)
	}
	latest := list()
	if latest[0].Version != "2" || latest[1].Version != "3" || latest[1].Mark != "103" || latest[0].Statement != hist.Rows[1].After.Statement {
		t.Fatal(latest)
	}
	if *read(d1).Statement != *original.Statement || *read(d2).Statement != *second.Statement {
		t.Fatal("overwrote original statement")
	}
	for _, table := range []string{"plans", "intents", "receipts", "entries"} {
		if _, err = db.Exec(ctx, "DELETE FROM manager_revision_"+table); err == nil {
			t.Fatal("editable evidence", table)
		}
	}
	later := preview(d2, "97", false, "")
	approve(later)
	act(&sup, later, "publish", 200)
	final := tick(later, "applied")
	if final.Revision != "3" || list()[0].Version != "3" {
		t.Fatal(final)
	}
	// Add two marked lots without inventing a fill on the first day. Day
	// two carries both at 103, marks at 97 and retains its exact close fees.
	change := preview(d1, "", false, "2")
	if change.Adjustment != "2" || len(change.Rows) != 2 ||
		change.Rows[0].Delta.ClosingLots != "2" || change.Rows[0].Delta.Balance != "0.00" ||
		change.Rows[0].Delta.Margin != "309.00" || change.Rows[1].Delta.PreviousLots != "2" ||
		change.Rows[1].Delta.HoldingPnL != "-180.00" || change.Rows[1].Delta.Fee != "0.00" {
		t.Fatal("incorrect inventory correction", change.Rows)
	}
	approve(change)
	act(&sup, change, "publish", 200)
	final = tick(change, "applied")
	active := list()
	if final.Revision != "4" || final.ActiveDay != "2026-12-28" || active[1].Adjustment != "2" ||
		active[0].Adjustment != "0" || active[0].Statement != change.Rows[1].After.Statement ||
		*read(d1).Statement != *original.Statement || *read(d2).Statement != *second.Statement {
		t.Fatal("wrong correction", active)
	}
	// A later price-only review of the tail must read its corrected basis,
	// including today closes that now coexist with more carried inventory.
	recheck := preview(d2, "98", false, "")
	if recheck.Rows[0].Before != active[0] {
		t.Fatal("missing revised basis", recheck.Rows)
	}
	act(&a, recheck, "cancel", 200)
	// Leave enough signed inventory to exercise a valid decrease even
	// while the owner is selling the newly available overnight lots.
	for _, movement := range []string{"200", "-1"} {
		j := preview(d2, "", false, movement)
		approve(j)
		act(&sup, j, "publish", 200)
		final = tick(j, "applied")
		if list()[0].Statement != j.Rows[0].After.Statement {
			t.Fatal("adjustment not applied", movement)
		}
	}
	latest = list()
	if latest[0].Adjustment != "199" || latest[1].Adjustment != "2" || final.Revision != "6" {
		t.Fatal("wrong cumulative adjustment", latest)
	}
	// A new ordinary cutoff must inherit the corrected mark, cash and lots
	// once, without applying either adjustment to today's execution totals.
	const d3 = "2026-12-28"
	if _, err := db.Exec(ctx, `
INSERT INTO manager_ops_calendar(market,day,state,note,daytype) VALUES('SHFE','2026-12-29','open','交易日','workday');
INSERT INTO manager_ops_price(contract,day,prevclose,prevsettle,settlement) VALUES('AG2703','2026-12-28',98,98,102)`); err != nil {
		t.Fatal(err)
	}
	if err := tickLane(ctx, db, m, time.Now(), controlLane); err != nil {
		t.Fatal(err)
	}
	step(d3, "cutoff")
	step(d3, "roll")
	step(d3, "settle")
	third := read(d3)
	if third.Statement.Opening != latest[0].Statement.Balance || third.Statement.PreviousLots != latest[0].Statement.ClosingLots || list()[0].Adjustment != "0" {
		t.Fatal("new day lost previous inventory", third.Statement)
	}
	b.call("POST", "market-schedule/runs/"+third.ID+"/action", `{"action":"approve","reason":"复核调整后的结转"}`, 200)
	step(d3, "publish")
	// Read the original marks and offsets for all three days again.
	triple := preview(d1, "104", false, "")
	if len(triple.Rows) != 3 || triple.Rows[1].Before.Adjustment != "199" || triple.Rows[2].After.Adjustment != "0" {
		t.Fatal("later adjustment lost", triple.Rows)
	}
	act(&a, triple, "cancel", 200)
	var count int
	if err = db.QueryRow(ctx, "SELECT count(*) FROM manager_revision_receipts").Scan(&count); err != nil || strconv.Itoa(count) != final.Revision {
		t.Fatal(count, err)
	}
}

func TestRevisionLaneIsolation(t *testing.T) {
	ctx := t.Context()
	db := testDB(t)
	startScheduleBridge(t, "-split")
	control := os.Getenv("MANAGER_MARKET_SOCKET")
	calc := filepath.Join(filepath.Dir(control), "settlement.sock")
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	b := dailyReviewer(t, &a)
	seedDaily(t, db, &a, &b)
	const m = "SHFE"
	manual := pointPlan{Mode: "manual"}
	a.call("POST", "market-schedule/plans", dailyBody(t, &a, m, "2026-12-24", "daily", "", true, dayPlan{manual, manual, manual, manual}), 200)
	b.call("POST", "market-schedule/plans/"+scheduleRead(&a, m).Versions[0].ID+"/review", rollApprove, 200)
	id := scheduleRead(&a, m).Runs[0].ID
	queue := func(action string) {
		t.Helper()
		a.call("POST", "market-schedule/runs/"+id+"/action", bulkBody(t, map[string]string{"action": action, "reason": "核验调度隔离"}), 200)
	}
	run := func(lane marketLane) {
		t.Helper()
		if e := tickLane(ctx, db, m, time.Now(), lane); e != nil {
			t.Fatal(e)
		}
	}
	current := func() clockRun {
		for _, r := range scheduleRead(&a, m).Runs {
			if r.ID == id {
				return r
			}
		}
		t.Fatal("missing original run")
		return clockRun{}
	}
	queue("cutoff")
	run(settlementLane)
	if current().Steps["cutoff"] != "queued" {
		t.Fatal("calculator claimed control action")
	}
	run(controlLane)
	queue("settle")
	run(controlLane)
	if current().Steps["settle"] != "queued" {
		t.Fatal("control process calculated settlement")
	}
	var cmd marketCommand
	if err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		var err error
		cmd, err = claimLane(ctx, tx, m, time.Now(), true, settlementLane)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	// Delay the independent settlement confirmation across an actual roll.
	if _, err := marketwire.Send(ctx, control, cmd.request); err == nil {
		t.Fatal("control accepted calculation")
	}
	wrong := cmd.request
	wrong.Action = "roll"
	if _, err := marketwire.Send(ctx, calc, wrong); err == nil {
		t.Fatal("calculation accepted a control command")
	}
	res, err := marketwire.Send(ctx, calc, cmd.request)
	if err != nil || !res.Confirms(cmd.request.Key) {
		t.Fatal(err, res.Code)
	}
	queue("roll")
	run(controlLane)
	r := current()
	if r.ActiveDay != "2026-12-25" || r.Steps["roll"] != "done" || r.Steps["settle"] != "running" {
		t.Fatal(r.Steps)
	}
	if err = pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error { return confirmMarket(ctx, tx, cmd, res, false) }); err != nil {
		t.Fatal(err)
	}
	if v := current(); v.Steps["settle"] != "done" || v.ActiveDay != r.ActiveDay || v.Fills != r.Fills {
		t.Fatal("late calculation rewound state", v.Steps)
	}
}
