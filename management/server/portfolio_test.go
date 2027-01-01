package main

import (
	"encoding/json"
	"net/http/httptest"
	"strconv"
	"testing"

	"github.com/jackc/pgx/v5"
)

const portfolioAPI = "market-schedule/portfolio"

func decodePortfolio[T any](t *testing.T, w *httptest.ResponseRecorder) T {
	t.Helper()
	var v T
	if err := json.Unmarshal(w.Body.Bytes(), &v); err != nil {
		t.Fatal(err)
	}
	return v
}

type portfolioResponse struct {
	Items  []portfolioRow
	Totals []portfolioTotal
	Total  int
}

func TestPortfolioAllocation(t *testing.T) {
	db := testDB(t)
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	b := dailyReviewer(t, &a)
	seedDaily(t, db, &a, &b)
	body := func(items ...portfolioBinding) string {
		return bulkBody(t, map[string]any{"items": items, "reason": "分户期初资金"})
	}
	first := portfolioBinding{"SHFE", "8001001", "AG2703", "960000"}
	second := portfolioBinding{"DCE", "8001001", "M2705", "970000"}
	b.call("POST", portfolioAPI, body(first), 403)
	a.call("POST", portfolioAPI, body(first, second), 409)
	a.call("POST", portfolioAPI, body(first, first), 409)
	for _, v := range []portfolioBinding{{"DCE", "8001001", "AG2703", "10"}, {"SHFE", "8001012", "AG2703", "10"}, {"SHFE", "8001001", "AG2703", "0.001"}} {
		a.call("POST", portfolioAPI, body(v), 409)
	}
	view := func(q string) portfolioResponse {
		return decodePortfolio[portfolioResponse](t, b.call("GET", portfolioAPI+q, "", 200))
	}
	if view("").Total != 0 {
		t.Fatal("partial registration")
	}
	second.Allocation = "950000"
	ids := decodePortfolio[struct{ Streams []string }](t, a.call("POST", portfolioAPI, body(first, second), 200)).Streams
	if len(ids) != 2 || ids[0] == ids[1] {
		t.Fatal(ids)
	}
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	one := view("?stream=" + ids[0])
	if one.Total != 1 || one.Items[0].Market != "SHFE" || one.Items[0].Allocation != "960000.00" || len(one.Totals) > 0 {
		t.Fatal(one)
	}
	unconfirmed := view("?account=8001001&day=2026-12-24")
	if unconfirmed.Total != 2 || len(unconfirmed.Totals) != 1 || unconfirmed.Totals[0].Complete || unconfirmed.Totals[0].Balance != "" || unconfirmed.Totals[0].Allocation != "1910000.00" {
		t.Fatal(unconfirmed)
	}
	if view("?market=SHFE&product=AG&contract=AG2703").Total != 1 {
		t.Fatal("wrong filter")
	}
	b.call("GET", portfolioAPI+"?day=2026-02-30", "", 400)
	a.call("POST", portfolioAPI, body(portfolioBinding{"SIMX", "8001001", "SIM2702", "20000"}), 409)
	dailyPreview(t, &a, "SHFE", "2026-12-24", dailyBinding{first.Account, first.Contract, "99"}, 409)
	dailyPreview(t, &a, ids[0], "2026-12-24", dailyBinding{"8001002", first.Contract, "99"}, 409)
	for i, item := range []portfolioBinding{first, second} {
		r := dailyPreview(t, &a, ids[i], "2026-12-24", dailyBinding{item.Account, item.Contract, "99"}, 200)
		if r.Current.Opening != item.Allocation+".00" {
			t.Fatal("opening cash duplicated", r)
		}
	}
	if _, err := db.Exec(t.Context(), "UPDATE manager_portfolio SET allocation=1"); err == nil {
		t.Fatal("mutable allocation")
	}
}
func TestPortfolioConcurrentFunding(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	// Two independent controllers read exactly the same pre-reservation snapshot.
	var txs [2]pgx.Tx
	for i := range txs {
		tx, err := db.BeginTx(ctx, pgx.TxOptions{IsoLevel: pgx.RepeatableRead})
		if err != nil {
			t.Fatal(err)
		}
		defer tx.Rollback(ctx)
		if _, err = tx.Exec(ctx, "SELECT count(*) FROM manager_book_modes"); err != nil {
			t.Fatal(err)
		}
		txs[i] = tx
	}
	for i, b := range []portfolioBinding{{"SHFE", "8001001", "AG2703", "1000000"}, {"DCE", "8001001", "M2705", "1000000"}} {
		_, err := registerStream(ctx, txs[i], b, "admin", "并发资金校验"+strconv.Itoa(i))
		if err == nil {
			err = txs[i].Commit(ctx)
		}
		if (err == nil) != (i == 0) {
			t.Fatal("funded stale allocation", i, err)
		}
	}
	var n int
	if e := db.QueryRow(ctx, "SELECT count(*) FROM manager_portfolio").Scan(&n); e != nil || n != 1 {
		t.Fatal(n, e)
	}
}

func TestPortfolioFundsCannotBeReused(t *testing.T) {
	db := testDB(t)
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	b := dailyReviewer(t, &a)
	seedDaily(t, db, &a, &b)
	input := fundInput{ClientID: "allocated-cash", Account: "8001001", Peer: "8001002", Kind: "transfer", Currency: "CNY", Amount: "200", Reason: "分配后复核"}
	stale := fundPreview(&a, input, "200.00")
	a.call("POST", portfolioAPI, bulkBody(t, map[string]any{"items": []portfolioBinding{{"SHFE", "8001001", "AG2703", "1926000"}}, "reason": "保留连续交易本金"}), 200)
	book := fundBooks(&a, input.Account, "CNY", 1)[0]
	if book.Spendable != "130.24" || !enoughFunds(book.Allocated, "1926000") {
		t.Fatal(book)
	}
	a.call("POST", "funds/preview", fundJSON(&a, input), 400)
	if _, err := db.Exec(t.Context(), "UPDATE manager_fund_balances SET held=held+200 WHERE account_id='8001001' AND currency='CNY'"); err == nil {
		t.Fatal("allocation bypass")
	}
	stale.Amount = "100"
	a.call("POST", "funds/requests", fundJSON(&a, stale), 409)
	input.Amount = "130.24"
	fundSend(&a, fundPreview(&a, input, "130.24"))
	if fundBooks(&a, input.Account, "CNY", 1)[0].Spendable != "0.00" {
		t.Fatal("reservation changed")
	}
	if _, err := db.Exec(t.Context(), "UPDATE manager_installation SET version=2"); err != nil {
		t.Fatal(err)
	}
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	if fundBooks(&a, input.Account, "CNY", 1)[0].Spendable != "0.00" {
		t.Fatal("migration double counted")
	}
}

// The live queue must not inherit the statement date filter or the 40-row
// history window. An unresolved publication continues to consume its slot.
func TestMarketBacklog(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	b := dailyReviewer(t, &a)
	seedDaily(t, db, &a, &b)
	body := bulkBody(t, map[string]any{"items": []portfolioBinding{{"SHFE", "8001001", "AG2703", "900000"}, {"DCE", "8001001", "M2705", "900000"}}, "reason": "独立积压测试"})
	ids := decodePortfolio[struct{ Streams []string }](t, a.call("POST", portfolioAPI, body, 200)).Streams
	var version int64
	if err := db.QueryRow(ctx, `INSERT INTO manager_market_versions(market,zone,day,next_day,scope,enabled,plan,base,state,proposer,reason)
 VALUES ($1,'Asia/Shanghai','2026-12-24','2026-12-25','daily',false,'{}','','archived','admin','history') RETURNING id`, ids[0]).Scan(&version); err != nil {
		t.Fatal(err)
	}
	_, err := db.Exec(ctx, `INSERT INTO manager_market_runs(market,day,version,data,closed,superseded)
 SELECT $1::text,date '2026-12-20'+n,$2,jsonb_build_object('id',n::text,'market',$1::text,
 'day',(date '2026-12-20'+n)::text,'next',(date '2026-12-21'+n)::text,'steps',jsonb_build_object(
 'roll','done','cutoff',CASE WHEN n=4 THEN 'waiting' ELSE 'done' END,
 'publish',CASE WHEN n=1 THEN 'frozen' WHEN n>4 THEN 'done' ELSE 'waiting' END)),n>4,n=0 FROM generate_series(0,45) n`, ids[0], version)
	if err != nil {
		t.Fatal(err)
	}
	check := func(count int, oldest string) {
		t.Helper()
		expect := postingQueue{Count: count, Limit: 3, Oldest: oldest}
		page := decodePortfolio[portfolioResponse](t, b.call("GET", portfolioAPI+"?day=2026-12-24", "", 200))
		if len(page.Items) != 2 {
			t.Fatal(page)
		}
		for _, item := range page.Items {
			want := expect
			if item.Stream == ids[1] {
				want = postingQueue{Limit: 3}
			}
			if item.Backlog != want {
				t.Fatal(item)
			}
		}
		view := decodePortfolio[struct {
			Backlog postingQueue
			Runs    []clockRun
			Warning string
		}](t, b.call("GET", "market-schedule?market="+ids[0], "", 200))
		if view.Backlog != expect || pendingDays(view.Runs) != count || (count == 3) != (view.Warning != "") {
			t.Fatal(view.Backlog, view.Warning)
		}
	}
	check(3, "2026-12-21")
	for i, want := range []string{"2026-12-22", "2026-12-23", ""} {
		if _, err = db.Exec(ctx, `UPDATE manager_market_runs SET data=jsonb_set(data,'{steps,publish}','"done"'),closed=true WHERE market=$1 AND day=date '2026-12-21'+$2::int`, ids[0], i); err != nil {
			t.Fatal(err)
		}
		check(2-i, want)
	}
}
