package main

import (
	"encoding/json"
	"reflect"
	"testing"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

func reportTestQuery(k reportKind) reportQuery {
	period := "day"
	if k.Key == "monthly" {
		period = "month"
	}
	return reportQuery{Kind: k.Key, Period: period, From: "2026-12-01", To: "2026-12-25", Groups: k.DefaultGroups, Filters: map[string]string{}}
}
func TestReportCatalogSQL(t *testing.T) {
	db := testDB(t)
	validateCatalog(t, db)
}
func validateCatalog(t *testing.T, db *pgxpool.Pool) {
	ctx := t.Context()
	tx, err := db.Begin(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback(ctx)
	p, _, err := reportPrincipal(ctx, tx, "admin")
	if err != nil {
		t.Fatal(err)
	}
	for _, k := range reportKinds {
		for _, detail := range []bool{false, true} {
			q := reportTestQuery(k)
			q.Detail = detail
			snap, err := reportSnapshot(ctx, tx, p, k, q)
			if err != nil {
				t.Fatal(err)
			}
			st := q.build(k, p, snap.prepared)
			var total int
			if err := tx.QueryRow(ctx, st.count, st.args...).Scan(&total); err != nil {
				t.Fatalf("%s count %v", k.Key, err)
			}
			rows, err := tx.Query(ctx, st.sql, st.args...)
			if err != nil {
				t.Fatalf("%s detail=%v %v", k.Key, detail, err)
			}
			got, err := pgx.CollectRows(rows, func(row pgx.CollectableRow) ([]any, error) { return row.Values() })
			if err != nil || total != len(got) || total == 0 && k.Key != "settlement" && k.Key != "riskEvents" {
				t.Fatalf("%s detail=%v rows=%d total=%d %v", k.Key, detail, len(got), total, err)
			}
		}
	}
}
func readReport(c *clientFixture, q reportQuery) reportResult {
	c.t.Helper()
	var out reportResult
	if err := json.Unmarshal(c.call("POST", "reports/query", bulkBody(c.t, reportRequest{Query: q}), 200).Body.Bytes(), &out); err != nil {
		c.t.Fatal(err)
	}
	return out
}

func TestReportEffectiveMetrics(t *testing.T) {
	db, c := fixtureReportAdmin(t)
	q := reportTestQuery(reportKinds[3])
	q.From = tradeDay
	q.Filters = map[string]string{"account": "8001001"}
	out := readReport(&c, q)
	if out.Total != 1 || out.Revision == "" {
		t.Fatalf("report metadata %+v", out)
	}
	row := out.Items[0]
	if row["amount"] != "7418660.0" || row["lots"] != "6" || row["fills"] != "4" || row["orders"] != "6" || row["fillRate"] != "46.1538" || row["cancelRate"] != "16.6667" || row["activeAccounts"] != "1" {
		t.Fatalf("wrong effective metrics %+v", row)
	}
	q.Detail = true
	for _, key := range q.Groups {
		q.Filters[key] = row[key]
	}
	detail := readReport(&c, q)
	if detail.Total != 7 || detail.Revision != out.Revision {
		t.Fatalf("wrong drilldown %d", detail.Total)
	}
	for _, r := range detail.Items {
		if r["fillStatus"] == "reversed" && (r["lots"] != "0" || r["price"] != "" || r["rawLots"] != "1") {
			t.Fatalf("reversal counted %+v", r)
		}
		if r["fillRate"] != "" || r["account"] != "8001001" || r["country"] != "中国" || r["groupType"] != "部门" {
			t.Fatalf("bad attribution %+v", r)
		}
	}
	q.Kind = "positions"
	q.Detail = false
	pos := readReport(&c, q).Items[0]
	if pos["lots"] != "6" || pos["cost"] != "7418660.0" {
		t.Fatalf("position amount %+v", pos)
	}
	q = reportTestQuery(reportKinds[9])
	q.From = tradeDay
	q.Filters = map[string]string{"account": "8001001"}
	diff := readReport(&c, q).Items[0]
	if diff["differences"] != "3" || diff["lotGap"] != "" {
		t.Fatalf("wrong differences %+v", diff)
	}
	q = reportTestQuery(reportKinds[2])
	q.Filters = map[string]string{"account": "8001001", "currency": "USD"}
	book := readReport(&c, q)
	if book.Items[0]["baseEquity"] != "7201.90" {
		t.Fatalf("wrong currency translation %+v", book.Items[0])
	}
	if _, err := db.Exec(t.Context(), "DELETE FROM manager_ops_fx WHERE day='2026-12-25' AND base='USD' AND basis='settlement'"); err != nil {
		t.Fatal(err)
	}
	c.call("POST", "reports/query", bulkBody(t, reportRequest{Query: q, Revision: book.Revision}), 409)
	if after := readReport(&c, q); after.Items[0]["baseEquity"] != "" {
		t.Fatal("substituted settlement quote")
	}
	q = reportTestQuery(reportKinds[5])
	q.Filters = map[string]string{"account": "8001001", "currency": "CNY"}
	profit := readReport(&c, q).Items[0]
	if profit["realized"] != "30000.00" || profit["unrealized"] != "8560.23" || profit["net"] != "37087.63" {
		t.Fatalf("profit %+v", profit)
	}
	q.Kind = "fees"
	if fees := readReport(&c, q).Items[0]; fees["feeIncome"] != "" || fees["fee"] != "1472.60" {
		t.Fatalf("invented income %+v", fees)
	}
}

func TestReportHistoryAndRisk(t *testing.T) {
	db, c := fixtureReportAdmin(t)
	ctx := t.Context()
	q := reportTestQuery(reportKinds[1])
	q.From = "2025-01-01"
	q.To = "2025-01-31"
	q.Filters = map[string]string{"account": "8001001"}
	if readReport(&c, q).Total != 0 {
		t.Fatal("unexpected 2025 fixture")
	}
	if _, err := db.Exec(ctx, `INSERT INTO manager_history(account_id,trade_day,equity,margin,pnl) VALUES
 ('8001001','2025-01-01',100,30,2),('8001001','2025-01-02',125,50,25),('8001001','2025-01-03',100,50,-25)`); err != nil {
		t.Fatal(err)
	}
	before := readReport(&c, q)
	if before.Total != 1 || before.Items[0]["samples"] != "3" || before.Items[0]["pnl"] != "2.00" || before.Items[0]["equity"] != "100.00" || before.Items[0]["margin"] != "50.00" {
		t.Fatalf("raw history %+v", before.Items)
	}
	if err := refreshReportHistory(ctx, db); err != nil {
		t.Fatal(err)
	}
	after := readReport(&c, q)
	if !reflect.DeepEqual(before.Items, after.Items) || before.Revision != after.Revision {
		t.Fatalf("preaggregation changed result %+v", after)
	}
	q.From = "2025-01-02"
	partial := readReport(&c, q)
	if partial.Items[0]["samples"] != "2" || partial.Items[0]["pnl"] != "0.00" {
		t.Fatal("full month leaked into partial range")
	}
	q.From = "2025-01-01"
	q.Kind = "risk"
	risk := readReport(&c, q).Items[0]
	if risk["maxDrawdown"] != "20.0000" || risk["riskChange"] != "20.0000" || risk["risk"] != "50.0000" {
		t.Fatalf("drawdown %+v", risk)
	}
	q.To = "2025-01-01"
	one := readReport(&c, q).Items[0]
	if one["maxDrawdown"] != "" || one["riskChange"] != "" {
		t.Fatal("single point supplied movement")
	}
	q = reportTestQuery(reportKinds[1])
	q.To = "2026-12-31"
	q.Filters = map[string]string{"account": "8001001"}
	full := readReport(&c, q)
	if full.Items[0]["equity"] != "2863950.24" {
		t.Fatal("current book lost to month view")
	}
	q.Groups = []string{"account"}
	c.call("POST", "reports/query", bulkBody(t, reportRequest{Query: q}), 400)
	q.Groups = []string{"account", "currency"}
	q.From = "2024-12-31"
	c.call("POST", "reports/query", bulkBody(t, reportRequest{Query: q}), 400)
}

func TestReportRiskEvents(t *testing.T) {
	db, admin := fixtureReportAdmin(t)
	ctx := t.Context()
	_, err := db.Exec(ctx, `UPDATE manager_accounts SET level='主账户' WHERE id='8001001'; INSERT INTO manager_risk_cases(source,day,scope,target,currency,kind,metric,threshold,version,contract,side,lots,observation,revision,proposer,reason)
 SELECT 'simulation','2026-12-25',s,t,'CNY',k,'','',0,'','',0,jsonb_build_object('members',members::jsonb),'r','p','test'
 FROM (VALUES ('account','8001001','warning','[{"id":"8001001"}]'),
 ('account','8001001','manual','[{"id":"8001001"}]'),
 ('group','自营交易','warning','[{"id":"8001001"}]'),
 ('family','8001001','warning','[{"id":"8001001"},{"id":"8001002"}]')) x(s,t,k,members)`)
	if err != nil {
		t.Fatal(err)
	}
	q := reportQuery{Kind: "riskEvents", Period: "day", From: tradeDay, To: tradeDay, Groups: []string{"period", "currency", "riskSource"}}
	a := readReport(&admin, q)
	if a.Total != 1 || a.Items[0]["cases"] != "4" || a.Items[0]["warnings"] != "3" || a.Items[0]["awaiting"] != "4" {
		t.Fatal(a.Items)
	}
	if _, err = db.Exec(ctx, `UPDATE manager_risk_cases SET state='approved',reviewer='r',reviewed_at=now() WHERE kind='manual'`); err != nil {
		t.Fatal(err)
	}
	b := readReport(&admin, q)
	if b.Revision == a.Revision || b.Items[0]["approvedCases"] != "1" || b.Items[0]["awaiting"] != "3" {
		t.Fatal(b.Items)
	}
	job := testReportJob(&admin, q, 200)
	if err := runReportJob(ctx, db); err != nil {
		t.Fatal(err)
	}
	admin.call("GET", "reports/jobs/"+job.ID+"/download", "", 200)
	admin.call("POST", "access/roles", `{"name":"风险统计","permissions":["accounts.read","funds.read","trades.read","risk.read","report.read"],"reason":"统计"}`, 200)
	admin.call("POST", "access/groups", `{"name":"单户","role":"风险统计","accounts":["8001001"],"reason":"单户"}`, 200)
	admin.call("POST", "access/users", `{"username":"operator01","password":"`+accessPassword+`","enabled":true,"group":"单户","reason":"测试"}`, 200)
	user := clientFixture{t: t, r: admin.r}
	signInOperator(&user, accessPassword)
	q.Detail = true
	if r := readReport(&user, q); r.Total != 2 {
		t.Fatal(r.Items)
	}
	q.Filters = map[string]string{"riskAction": "warning"}
	if r := readReport(&user, q); r.Total != 1 || r.Items[0]["riskScope"] != "account" || r.Items[0]["caseId"] == "" {
		t.Fatal(r.Items)
	}

	admin.call("POST", "access/groups", `{"name":"整组","role":"风险统计","groups":["自营交易"],"reason":"按组"}`, 200)
	admin.call("POST", "access/users", `{"username":"operator02","password":"`+accessPassword+`","enabled":true,"group":"整组","reason":"测试"}`, 200)
	team := clientFixture{t: t, r: admin.r}
	team.firstLogin("operator02", accessPassword)
	if r := readReport(&team, q); r.Total != 2 {
		t.Fatal(r.Items)
	}
}
