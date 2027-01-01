package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"gtrader/manager/internal/marketwire"
)

// This is the normal HTTP + PostgreSQL + bridge + C++ local-counter path.
// Only the fixture and observation queries use SQL directly. Calendar ticks
// are deterministic; the matching owners continue asynchronously throughout.
func TestPortfolioContinuity(t *testing.T) { runPortfolio(t, 2, 2, 1, 1, false) }
func TestPortfolioLoad(t *testing.T) {
	raw := os.Getenv("MANAGER_PORTFOLIO_LOAD")
	if raw == "" {
		t.Skip("opt into private offline owner pressure with MANAGER_PORTFOLIO_LOAD=8 (128 streams)")
	}
	accounts, err := strconv.Atoi(raw)
	if err != nil || accounts < 1 || accounts > 12 {
		t.Fatal("expected 1..12 accounts each spanning 16 contracts")
	}
	runPortfolio(t, accounts, 4, 2, 2, true)
}
func portfolioSeed(t *testing.T, db *pgxpool.Pool, a, b *clientFixture, accounts, markets, products, contracts int) []portfolioBinding {
	t.Helper()
	ctx := t.Context()
	// Accounts each have one finite CNY book shared by all allocations.
	_, err := db.Exec(ctx, `INSERT INTO manager_accounts(id,name,group_name,status,equity)
 SELECT (7100000+i)::text,'组合演练'||i,'自营交易','正常',20000000
 FROM generate_series(1,$1::int) i`, accounts)
	if err != nil {
		t.Fatal(err)
	}
	var rules []rateRule
	var bindings []portfolioBinding
	for m := range markets {
		code := fmt.Sprintf("EX%d", m)
		zone := []string{"Asia/Shanghai", "America/New_York", "Europe/London", "Asia/Tokyo"}[m]
		margin := sampleRate("margin", "exchange", code, strconv.Itoa(8+m))
		fee := sampleRate("fee", "exchange", code, "0")
		fee.Fixed, fee.Start, margin.Start = "1", "2026-12-24", "2026-12-24"
		rules = append(rules, margin, fee)
		if _, err = db.Exec(ctx, `INSERT INTO manager_ops_exchange(code,name,timezone) VALUES($1,$1,$2)`, code, zone); err != nil {
			t.Fatal(err)
		}
		if _, err = db.Exec(ctx, `INSERT INTO manager_ops_calendar(market,day,state,daytype,note)
  SELECT $1,d,CASE WHEN extract(isodow FROM d)>5 THEN 'closed' ELSE 'open' END,
  CASE WHEN extract(isodow FROM d)>5 THEN 'holiday' ELSE 'workday' END,'离线压测'
  FROM generate_series('2026-12-24'::date,'2026-12-31'::date,'1 day'::interval) d`, code); err != nil {
			t.Fatal(err)
		}
		for p := range products {
			product := fmt.Sprintf("FP%d%d", m, p)
			if _, err = db.Exec(ctx, `INSERT INTO manager_ops_product(code,market,name,currency)VALUES($1,$2,$1,'CNY')`, product, code); err != nil {
				t.Fatal(err)
			}
			for c := range contracts {
				contract := fmt.Sprintf("%s270%d", product, c+1)
				if _, err = db.Exec(ctx, `INSERT INTO manager_ops_contract(code,product,expires,multiplier,tick)VALUES($1,$2,'2027-02-22',$3,1)`, contract, product, 5+5*p); err != nil {
					t.Fatal(err)
				}
				if _, err = db.Exec(ctx, `INSERT INTO manager_ops_price(contract,day,prevclose,prevsettle,settlement)
    SELECT $1,day,99,99,100+(day-'2026-12-24'::date) FROM manager_ops_calendar WHERE market=$2 AND state='open'`, contract, code); err != nil {
					t.Fatal(err)
				}
				for i := 1; i <= accounts; i++ {
					bindings = append(bindings, portfolioBinding{code, strconv.Itoa(7100000 + i), contract, "1000000"})
				}
			}
		}
	}
	approveDaily(t, a, b, rules)
	return bindings
}

func runPortfolio(t *testing.T, accounts, markets, products, contracts int, stress bool) {
	t.Helper()
	ctx := t.Context()
	db := testDB(t)
	startPacedBridge(t, stress, "-split")
	control := os.Getenv("MANAGER_MARKET_SOCKET")
	calc := filepath.Join(filepath.Dir(control), "settlement.sock")
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	reviewer := dailyReviewer(t, &a)
	supervisor := revisionSupervisor(t, &a)
	bindings := portfolioSeed(t, db, &a, &reviewer, accounts, markets, products, contracts)
	{
		openProfile(&a, "7111111", "自营交易", "主账户", "", 200)
		if _, err := db.Exec(ctx, "UPDATE manager_accounts SET level='子账户',parent_id='7111111' WHERE id BETWEEN '7100001' AND '7100012'"); err != nil {
			t.Fatal(err)
		}
		a.call("POST", "counter-accounts", gatewayDraft, 200)
		var routes []map[string]any
		for i := range markets {
			routes = append(routes, map[string]any{"market": fmt.Sprintf("EX%d", i), "counter": "CN01", "version": 1})
		}
		a.call("PUT", "account-links/routes", bulkBody(t, map[string]any{"account": "7111111", "version": 1, "direct": false, "routes": routes, "reason": "分市场结算"}), 200)
	}
	start := time.Now()
	n := len(bindings)
	intake := func(path string, items any) []string {
		t.Helper()
		request := map[string]any{"items": items}
		if path == "" {
			request["reason"] = "跨市场联验"
		}
		result := decodePortfolio[struct{ IDs, Streams []string }](t, a.call("POST", portfolioAPI+path, bulkBody(t, request), 200))
		if path == "" {
			result.IDs = result.Streams
		}
		if len(result.IDs) != n {
			t.Fatal(path, len(result.IDs))
		}
		return result.IDs
	}
	keys := intake("", bindings)
	operate := func(who *clientFixture, kind, action string, ids []string) {
		t.Helper()
		targets := make([]portfolioTarget, n)
		for i := range keys {
			targets[i] = portfolioTarget{keys[i], ids[i]}
		}
		body := bulkBody(t, map[string]any{"kind": kind, "action": action, "items": targets, "reason": "逐笔核对操作"})
		out := decodePortfolio[struct{ Results []operationResult }](t, who.call("POST", portfolioAPI+"/operations", body, 200))
		if len(out.Results) != n {
			t.Fatal("missing per-stream results")
		}
		for i, r := range out.Results {
			if !r.Accepted || r.portfolioTarget != targets[i] {
				t.Fatalf("request %s/%s %d %+v", kind, action, i, r)
			}
		}
	}
	dates := []string{"2026-12-24", "2026-12-25", "2026-12-28", "2026-12-29", "2026-12-30"}
	due := pointPlan{Mode: "timed", Clock: "15:00"}
	plan := dayPlan{due, due, due, pointPlan{Mode: "immediate"}}
	plans := make([]planProposal, n)
	yes := true
	for i, b := range bindings {
		binding := dailyBinding{b.Account, b.Contract, "99"}
		rates := dailyPreview(t, &a, keys[i], dates[0], binding, 200)
		plans[i] = planProposal{Market: keys[i], Day: dates[0], Scope: "daily", Plan: plan, Enabled: &yes, Binding: &binding, Rates: &rates, Reason: "多市场参数核对"}
	}
	checkTodo := func(kind string, ids []string) {
		t.Helper()
		if stress {
			return
		}
		for _, who := range []*clientFixture{&a, &reviewer} {
			result := decodePortfolio[struct{ Items []approvalRecord }](t, who.call("GET", "approvals?kind="+kind+"&view=todo", "", 200))
			if who == &a {
				if len(result.Items) != 0 {
					t.Fatal("self-review offered", kind)
				}
				continue
			}
			if len(result.Items) != len(ids) {
				t.Fatal("review count", kind, len(result.Items), len(ids))
			}
			seen := map[string]string{}
			for _, item := range result.Items {
				if item.Query["targetId"] != item.ID || item.Query["task"] != kind || item.Query["schedule"] != "1" || item.Query["day"] == "" {
					t.Fatal("incorrect approval target", item)
				}
				seen[item.Query["desk"]] = item.ID
			}
			for i, k := range keys {
				if seen[k] != ids[i] {
					t.Fatal("approval stream", kind, k, seen[k], ids[i])
				}
			}
		}
	}
	planIDs := intake("/plans", plans)
	checkTodo("schedule", planIDs)
	operate(&reviewer, "plan", "approved", planIDs)
	t.Logf("streams=%d markets=%d accounts=%d products=%d contracts=%d prepare_ms=%d", n, markets, accounts, markets*products, markets*products*contracts, time.Since(start).Milliseconds())
	// A stale stream-id pair is not allowed to select some other account's job.
	wrong := bulkBody(t, map[string]any{"kind": "run", "action": "approve", "reason": "禁止串户", "items": []portfolioTarget{{keys[0], "999999999"}}})
	if decodePortfolio[struct{ Results []operationResult }](t, reviewer.call("POST", portfolioAPI+"/operations", wrong, 200)).Results[0].Accepted {
		t.Fatal("stale id accepted")
	}
	numbers := func(query string, args ...any) int64 {
		t.Helper()
		var x int64
		if e := db.QueryRow(ctx, query, args...).Scan(&x); e != nil {
			t.Fatal(e)
		}
		return x
	}
	var lastFills int64
	lastByKey := map[string]int64{}
	settled := int64(0)
	var marks func(int)
	if !stress {
		marks = portfolioDesk(t, db)
	}
	settle := func(idx int) {
		t.Helper()
		clock, err := time.Parse(time.RFC3339, dates[idx]+"T23:59:00Z")
		if err != nil {
			t.Fatal(err)
		}
		begin := time.Now()
		tick := func(lane marketLane) {
			t.Helper()
			path := control
			if lane == settlementLane {
				path = calc
			}
			t.Setenv("MANAGER_MARKET_SOCKET", path)
			if e := runMarketLane(ctx, db, clock, lane); e != nil {
				t.Fatal(e)
			}
		}
		tick(controlLane) // cutoff
		if !stress && idx == 1 {
			marks(0)
		}
		if stress {
			time.Sleep(2800 * time.Millisecond)
		}
		tick(controlLane) // roll
		// Exercise a missing cold response after both quantity revisions.
		// This is confined to the small fault fixture. Load runs must still
		// fail on any frozen step, without implicit lookup or retry.
		var missing map[string]marketwire.Receipt
		if !stress && idx == 2 {
			var ids []string
			ids, missing = losePortfolioReceipts(t, db, keys, clock, calc)
			tick(settlementLane)
			if numbers(`SELECT count(*) FROM manager_market_runs WHERE day=$1::date
              AND data->'steps'->>'settle'='frozen' AND data->'steps'->>'roll'='done'`, dates[idx]) != int64(n) {
				t.Fatal("frozen settlements must stay frozen until explicitly checked")
			}
			operate(&a, "run", "resolve", ids)
		}
		tick(settlementLane)
		t.Setenv("MANAGER_MARKET_SOCKET", control)
		query := func() map[string]clockRun {
			t.Helper()
			rows, e := db.Query(ctx, "SELECT data FROM manager_market_runs WHERE day=$1::date AND NOT superseded", dates[idx])
			if e != nil {
				t.Fatal(e)
			}
			defer rows.Close()
			snapshots := map[string]clockRun{}
			for rows.Next() {
				var r clockRun
				if e = rows.Scan(&r); e != nil {
					t.Fatal(e)
				}
				snapshots[r.Market] = r
			}
			if e = rows.Err(); e != nil || len(snapshots) != n {
				t.Fatal(len(snapshots), n, e)
			}
			return snapshots
		}
		current := query()
		ids := make([]string, n)
		for i, key := range keys {
			r := current[key]
			if r.Steps["settle"] != "done" || r.Steps["roll"] != "done" || r.ActiveDay != dates[idx+1] || r.Statement == nil {
				t.Fatal(key, "day", idx, r.Steps, r.Detail)
			}
			if original, ok := missing[key]; ok {
				var recorded marketwire.Receipt
				err := db.QueryRow(ctx, `SELECT response FROM manager_market_intents
          WHERE run=$1::text::bigint AND step='settle' AND nonce=$2::text::uuid`, r.ID, original.Nonce).Scan(&recorded)
				if err != nil || original != recorded || !r.At["settle"].Equal(original.At) ||
					r.Evidence != original.Evidence || r.Actors["resolve.settle"] == "" {
					t.Fatal("lookup did not confirm the original receipt", key, err)
				}
			}
			ids[i] = r.ID
		}
		if len(missing) > 0 {
			t.Logf("operator lookup confirmed %d original settlement receipts after rollover", len(missing))
		}
		checkTodo("posting", ids)
		operate(&reviewer, "run", "approve", ids)
		tick(controlLane)
		lastFills = 0
		for key, r := range query() {
			if r.Steps["publish"] != "done" || r.ActiveDay != dates[idx+1] {
				t.Fatal("publication", key, r.Detail, r.Steps)
			}
			fills, e := strconv.ParseInt(r.Fills, 10, 64)
			if e != nil || fills <= lastByKey[key] {
				t.Fatal("fills did not advance", key, fills)
			}
			lastByKey[key] = fills
			lastFills += fills
		}
		settled = numbers(`SELECT sum((statement->>'opened')::bigint+(statement->>'closeToday')::bigint+(statement->>'closeYesterday')::bigint)::bigint FROM manager_daily_closings`)
		t.Logf("day=%s posted=%d cumulative_fills=%d settled_fills=%d duration_ms=%d", dates[idx], n, lastFills, settled, time.Since(begin).Milliseconds())
	}
	settle(0)
	settle(1)
	if !stress {
		marks(1)
	}
	const periodURL = portfolioAPI + "/period?from=2026-12-24&to=2026-12-25&group=master"
	const closeURL = portfolioAPI + "/families?day=2026-12-25"
	var originalNet string
	var before string
	if !stress {
		before = verifyFamilyClose(t, &a, &reviewer, closeURL, 1, "")
		reviewer.call("GET", periodURL, "", 403)
		original := decodePortfolio[periodReport](t, a.call("GET", periodURL, "", 200))
		if original.Days != 2 || len(original.Groups) != 1 || len(original.Groups[0].Lines) != 8 || original.Groups[0].Corrected != 0 || original.Groups[0].Amounts["net"] == "" || len(original.Checks) != 2 || original.Checks[0].Differences != nil || original.Checks[1].Status != "已复核" {
			t.Fatal(original)
		}
		verifyPeriodExport(t, db, &a, original)
		periodJob(&a, original.Revision, 200)
		originalNet = original.Groups[0].Amounts["net"]
		a.call("GET", portfolioAPI+"/period?from=2026-12-25&to=2026-12-24&group=master", "", 400)
		a.call("GET", portfolioAPI+"/period?from=2026-12-24&to=2026-12-25&group=wrong", "", 400)
	}
	correct := func(delta string, serial int) {
		t.Helper()
		since := time.Now()
		input := make([]revisionInput, n)
		for i, m := range keys {
			input[i] = revisionInput{Market: m, Scope: "account", Target: bindings[i].Account, Day: dates[0], Adjustment: delta, Reason: "追溯持仓差异"}
			if serial == 1 {
				input[i].Mark = "102"
			}
		}
		ids := intake("/revisions", input)
		for i := 0; i < n && numbers("SELECT count(*) FROM manager_revision_jobs WHERE state='computing'") > 0; i++ {
			if e := calculatePending(ctx, db); e != nil {
				t.Fatal(e)
			}
		}
		if n1 := numbers("SELECT count(*) FROM manager_revision_jobs WHERE state='preview'"); n1 != int64(n) {
			var msg string
			_ = db.QueryRow(ctx, "SELECT data->>'detail' FROM manager_revision_jobs WHERE state='failed' LIMIT 1").Scan(&msg)
			t.Fatal("incomplete calculation", n1, msg)
		}
		for _, id := range ids {
			job := decodePortfolio[revisionJob](t, reviewer.call("GET", "market-schedule/revisions/"+id, "", 200))
			if len(job.Rows) != 2 || job.Rows[0].Delta.ClosingLots != delta || job.Rows[1].Delta.PreviousLots != delta || job.Rows[1].Delta.ClosingLots != delta ||
				job.Rows[0].Delta.Fee != "0.00" || job.Rows[1].Delta.Fee != "0.00" {
				t.Fatalf("unexpected changes job=%s %+v", id, job.Rows)
			}
		}
		operate(&a, "revision", "submit", ids)
		checkTodo("revision", ids)
		operate(&reviewer, "revision", "approve", ids)
		operate(&supervisor, "revision", "publish", ids)
		// Observe at least one synthetic pacing interval before recording
		// the next receipt. Waiting is counted separately from dispatch.
		if stress {
			time.Sleep(1150 * time.Millisecond)
		} else {
			time.Sleep(150 * time.Millisecond)
		}
		ready := time.Now()
		for i := 0; i < n && numbers("SELECT count(*) FROM manager_revision_jobs WHERE state='queued'") > 0; i++ {
			if e := publishRevisions(ctx, db); e != nil {
				t.Fatal(e)
			}
		}
		fills := int64(0)
		for i, id := range ids {
			job := decodePortfolio[revisionJob](t, a.call("GET", "market-schedule/revisions/"+id, "", 200))
			if job.State != "applied" || job.Market != keys[i] || job.ActiveDay != dates[2] || job.Revision != strconv.Itoa(serial) {
				t.Fatal("unexpected job", id, job.State, job.Detail)
			}
			v, e := strconv.ParseInt(job.Fills, 10, 64)
			if e != nil || v <= lastByKey[job.Market] {
				t.Fatal("stalled stream", job.Market, v, lastByKey[job.Market])
			}
			lastByKey[job.Market] = v
			fills += v
		}
		t.Logf("serial=%d delta=%s applied=%d rows=%d fills_before=%d fills_after=%d batch_ms=%d publish_and_check_ms=%d", serial, delta, n, 2*n, lastFills, fills, time.Since(since).Milliseconds(), time.Since(ready).Milliseconds())
		lastFills = fills
	}
	// A conservative reserve allows a controlled decrease even if the
	// stress owner continues closing during the approval interval.
	delta := int64(128)
	if stress {
		delta = 1600
	}
	correct(strconv.FormatInt(delta, 10), 1)
	if !stress {
		marks(2)
	}
	correct("-2", 2)
	if !stress {
		marks(3)
	}
	if !stress {
		revised := decodePortfolio[periodReport](t, a.call("GET", periodURL, "", 200))
		if len(revised.Groups) != 1 || len(revised.Checks) != 2 || revised.Checks[1].Differences != nil || revised.Checks[1].Status != "结算已变化，需重核" {
			t.Fatal(revised)
		}
		if err := runReportJob(t.Context(), db); err != nil {
			t.Fatal(err)
		}
		if jobs := jobsFor(&a); len(jobs) != 2 || jobs[0].State != "failed" || jobs[0].Rows != 0 {
			t.Fatal(jobs)
		}
		g := revised.Groups[0]
		if g.Corrected != 8 || g.Corrections != 16 || g.Missing != 0 || len(g.Lines) != 8 || closeAdd(originalNet, g.Amounts["change"]) != g.Amounts["net"] {
			t.Fatal(g)
		}
		var fee, cost, income string
		if err := db.QueryRow(ctx, `SELECT sum((statement->>'fee')::numeric)::text,sum((statement->>'exchangeCost')::numeric)::text,sum((statement->>'companyIncome')::numeric)::text FROM manager_effective_days WHERE day IN ('2026-12-24','2026-12-25')`).Scan(&fee, &cost, &income); err != nil || g.Amounts["fee"] != fee || g.Amounts["cost"] != cost || g.Amounts["income"] != income {
			t.Fatal(err, g.Amounts, fee, cost, income)
		}
		verifyFamilyClose(t, &a, &reviewer, closeURL, 3, before)
		verifyOpeningHistory(t, db, bindings[0], dates[1], dates[2])
	}
	// Normal settlement must inherit the corrected quantities, even if closes
	// from the current trading day were already accepted on the previous book.
	settle(2)
	if stress {
		settle(3)
		checkStressIntervals(t, filepath.Dir(control), keys)
		family := decodePortfolio[familyReport](t, a.call("GET", closeURL, "", 200))
		if len(family.Accounts) != accounts || len(family.Masters) != 1 || family.Masters[0].Count != n || family.Masters[0].Bill == nil || len(family.Counters) != 1 || family.Counters[0].Snapshot == "" {
			t.Fatal("incomplete family summary under load")
		}
		t.Logf("family close confirmed accounts=%d books=%d", accounts, n)
	}
	if numbers(`SELECT count(*) FROM manager_effective_days d JOIN manager_daily_closings c USING(run)
 WHERE d.day IN ('2026-12-24','2026-12-25') AND d.version=3 AND d.published
 AND (d.statement->>'closingLots')::bigint=(c.statement->>'closingLots')::bigint+$1
 AND d.statement->>'opened'=c.statement->>'opened' AND d.statement->>'closeToday'=c.statement->>'closeToday'
 AND d.statement->>'closeYesterday'=c.statement->>'closeYesterday'`, delta-2) != int64(2*n) {
		t.Fatal("wrong revised quantities")
	}
	if numbers(`SELECT count(*) FROM manager_effective_days p JOIN manager_effective_days d ON d.market=p.market AND d.day=p.following
 WHERE d.day='2026-12-28' AND d.statement->>'previousLots'=p.statement->>'closingLots'
 AND d.statement->>'opening'=p.statement->>'balance'`) != int64(n) {
		t.Fatal("did not carry new basis")
	}
	response := decodePortfolio[portfolioResponse](t, a.call("GET", portfolioAPI+"?day="+dates[1], "", 200))
	if response.Total != n || len(response.Items) != min(n, 20) || len(response.Totals) != accounts {
		t.Fatal("pagination/scope", response.Total, len(response.Items), len(response.Totals))
	}
	for _, v := range response.Totals {
		if !v.Complete || v.Allocation != fmt.Sprintf("%d.00", 1000000*n/accounts) || rateNumber(v.Balance).Sub(rateNumber(v.Balance), rateNumber(v.Margin)).Cmp(rateNumber(v.Available)) != 0 {
			t.Fatal("account reconciliation", v)
		}
	}
	if numbers("SELECT count(*) FROM manager_revision_receipts") != int64(2*n) || numbers("SELECT count(*) FROM manager_revision_jobs WHERE state!='applied'") != 0 {
		t.Fatal("unresolved outcomes")
	}
	{
		// Exercise both reporting queries in the regular fixture as well.
		// Resolve advances started_at, so exclude those read-only lookups.
		originalCount := 2 * n
		if stress {
			originalCount = 4 * n
		}
		var count int
		var median, p99, worst float64
		var over8s int
		if err := db.QueryRow(ctx, `WITH observed AS (
   SELECT extract(epoch FROM ((response->>'At')::timestamptz-started_at))*1000 AS ms
   FROM manager_market_intents i JOIN manager_market_runs m ON m.id=i.run
   WHERE step='settle' AND response IS NOT NULL AND NOT (m.data->'actors' ? 'resolve.settle')
 ) SELECT count(ms),percentile_disc(0.5) WITHIN GROUP(ORDER BY ms),
 percentile_disc(0.99) WITHIN GROUP(ORDER BY ms),max(ms),count(*) FILTER (WHERE ms>=8000) FROM observed`).Scan(&count, &median, &p99, &worst, &over8s); err != nil || count != originalCount {
			t.Fatal("incomplete settlement timings", count, err)
		}
		t.Logf("settlement_registration_to_bridge count=%d p50_ms=%.3f p99_ms=%.3f max_ms=%.3f at_least_8s=%d", count, median, p99, worst, over8s)
		if err := db.QueryRow(ctx, `WITH observed AS (
     SELECT extract(epoch FROM (j.changed_at-i.created_at))*1000 AS ms
     FROM manager_revision_intents i JOIN manager_revision_receipts r USING(job,nonce)
     JOIN manager_revision_jobs j ON j.id=i.job AND j.state='applied'
    ) SELECT count(*),percentile_disc(0.5) WITHIN GROUP(ORDER BY ms),
      percentile_disc(0.99) WITHIN GROUP(ORDER BY ms),max(ms) FROM observed`).Scan(&count, &median, &p99, &worst); err != nil || count != 2*n {
			t.Fatal("incomplete timings", err)
		}
		t.Logf("revision_registration_to_applied count=%d p50_ms=%.3f p99_ms=%.3f max_ms=%.3f", count, median, p99, worst)
	}
	if !stress {
		for _, key := range keys {
			for _, day := range dates[:2] {
				path := portfolioAPI + "/versions?stream=" + key + "&day=" + day
				reviewer.call("GET", path, "", 403)
				r := decodePortfolio[ledgerHistory](t, a.call("GET", path, "", 200))
				if len(r.Items) != 3 || r.Items[0].Delta != nil || r.Items[1].Delta == nil || r.Items[1].Delta.ClosingLots != "128" || r.Items[2].Delta == nil || r.Items[2].Delta.ClosingLots != "-2" || r.Snapshot == "" {
					t.Fatal("version deltas", r)
				}
				a.call("GET", path+"&export=1&snapshot=stale", "", 409)
				out := a.call("GET", path+"&export=1&snapshot="+r.Snapshot, "", 200)
				if out.Header().Get("Content-Type") != "text/csv; charset=utf-8" {
					t.Fatal("snapshot export")
				}
			}
		}
	}
	// Recreate a lost response on just one of the accounts. Even if the
	// old statement is visible, the subtotal must not claim completeness.
	if !stress {
		if _, err := db.Exec(ctx, `INSERT INTO manager_revision_jobs(market,state,data)
  VALUES($1,'frozen','{"day":"2026-12-24","through":"2026-12-25","nonce":"unknown"}')`, keys[0]); err != nil {
			t.Fatal(err)
		}
		partial := decodePortfolio[periodReport](t, a.call("GET", strings.Replace(periodURL, "group=master", "group=account", 1), "", 200))
		if len(partial.Groups) != 2 || partial.Groups[0].Amounts != nil || partial.Groups[0].Missing != 2 || partial.Groups[1].Amounts == nil {
			t.Fatal(partial.Groups)
		}
		frozen := decodePortfolio[familyReport](t, a.call("GET", closeURL, "", 200))
		if frozen.Masters[0].Bill != nil || frozen.Counters[0].Snapshot != "" || frozen.Accounts[1].Bill == nil {
			t.Fatal("incomplete family was counted or unrelated sub-account lost")
		}
		a.call("GET", portfolioAPI+"/versions?stream="+keys[0]+"&day="+dates[1], "", 409)
		r := decodePortfolio[portfolioResponse](t, a.call("GET", portfolioAPI+"?day="+dates[1], "", 200))
		if len(r.Totals) != accounts || r.Totals[0].Complete || r.Totals[0].Available != "" || !r.Totals[1].Complete || r.Items[0].State != "frozen" {
			t.Fatal("unconfirmed subtotal", r.Totals)
		}
	}
	closings := numbers("SELECT count(*) FROM manager_daily_closings")
	entries := numbers("SELECT count(*) FROM manager_revision_entries")
	if closings != int64(3*n) && !stress || closings != int64(4*n) && stress || entries != int64(4*n) {
		t.Fatal("incomplete statement history", closings, entries)
	}
	t.Logf("confirmed=%d corrected=%d version_entries=%d distinct_settled_fills=%d total_ms=%d", closings, 2*n, entries, settled, time.Since(start).Milliseconds())
}

// For each private owner execute the original request exactly once, but pass
// an unknown outcome to the normal confirmation path. Keep the real receipt
// only in the test observer for checking the operator-initiated lookup.
func losePortfolioReceipts(t *testing.T, db *pgxpool.Pool, keys []string, clock time.Time, calc string) ([]string, map[string]marketwire.Receipt) {
	t.Helper()
	ctx := t.Context()
	ids := make([]string, len(keys))
	saved := make(map[string]marketwire.Receipt, len(keys))
	for i, key := range keys {
		var cmd marketCommand
		if err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
			var e error
			cmd, e = claimLane(ctx, tx, key, clock, true, settlementLane)
			return e
		}); err != nil || cmd.request.Action != "settle" || cmd.request.Lookup || cmd.request.Market != key {
			t.Fatal("missing original settlement intent", key, err)
		}
		res, err := marketwire.Send(ctx, calc, cmd.request)
		if err != nil || !res.Confirms(cmd.request.Key) {
			t.Fatal("missing original bridge response", key, err)
		}
		if err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
			return confirmMarket(ctx, tx, cmd, marketwire.Receipt{}, true)
		}); err != nil {
			t.Fatal(err)
		}
		ids[i] = cmd.id
		saved[key] = res
	}
	return ids, saved
}
