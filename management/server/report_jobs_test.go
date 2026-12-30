package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"os"
	"reflect"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
	"github.com/xuri/excelize/v2"
)

func fixtureReportAdmin(t *testing.T) (*pgxpool.Pool, clientFixture) {
	t.Helper()
	db := testDB(t)
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	return db, admin
}
func testReportJob(c *clientFixture, q reportQuery, status int) reportJob {
	c.t.Helper()
	w := c.call("POST", "reports/jobs", bulkBody(c.t, map[string]any{"query": q, "revision": readReport(c, q).Revision}), status)
	var item reportJob
	if status == 200 {
		if err := json.Unmarshal(w.Body.Bytes(), &item); err != nil || item.State != "queued" || item.ID == "" || item.CreatedAt == "" || item.FinishedAt != "" || item.ExpiresAt == "" {
			c.t.Fatalf("bad job %+v %v", item, err)
		}
	}
	return item
}
func jobsFor(c *clientFixture) []reportJob {
	c.t.Helper()
	var items struct{ Items []reportJob }
	if err := json.Unmarshal(c.call("GET", "reports/jobs", "", 200).Body.Bytes(), &items); err != nil || items.Items == nil {
		c.t.Fatalf("bad jobs %v", err)
	}
	return items.Items
}

func TestReportWorkbookAndQueue(t *testing.T) {
	db, c := fixtureReportAdmin(t)
	q := reportTestQuery(reportKinds[0])
	q.Detail = true
	first := testReportJob(&c, q, 200)
	path := "reports/jobs/" + first.ID + "/download"
	c.call("GET", path, "", 409)
	viewer := clientFixture{t: t, r: c.r}
	viewer.signIn("viewer")
	viewer.call("GET", path, "", 403)
	viewer.call("GET", "reports/jobs", "", 403)
	testReportJob(&viewer, q, 403)
	done := make(chan error, 2)
	for range 2 {
		go func() { done <- runReportJob(t.Context(), db) }()
	}
	for range 2 {
		if err := <-done; err != nil {
			t.Fatal(err)
		}
	}
	items := jobsFor(&c)
	out := readReport(&c, q)
	if len(items) != 1 || items[0].State != "ready" || items[0].Rows != out.Total || out.Total <= 20 || items[0].FinishedAt == "" {
		t.Fatalf("job not complete %+v", items)
	}
	data := c.call("GET", path, "", 200)
	book, err := excelize.OpenReader(bytes.NewReader(data.Body.Bytes()))
	if err != nil {
		t.Fatal(err)
	}
	defer book.Close()
	rows, err := book.GetRows("统计结果")
	if err != nil || len(rows) != out.Total+1 || len(rows[0]) != len(out.Columns) {
		t.Fatalf("xlsx rows %d %v", len(rows), err)
	}
	for i, col := range out.Columns {
		if rows[1][i] != out.Items[0][col.Key] {
			t.Fatalf("%s inaccurate export %q vs %q", col.Key, rows[1][i], out.Items[0][col.Key])
		}
	}
	if notes, err := book.GetRows("统计口径"); err != nil || len(notes) < 6 || notes[0][1] != out.Note {
		t.Fatal("missing source notes")
	}
	var n int
	if err := db.QueryRow(t.Context(), "SELECT count(*) FROM manager_audit WHERE action='生成报表' AND target=$1", first.ID).Scan(&n); err != nil || n != 1 {
		t.Fatalf("worker duplicated job %d %v", n, err)
	}
	if _, err := db.Exec(t.Context(), "UPDATE manager_report_jobs SET expires_at=now()-interval '1 hour'"); err != nil {
		t.Fatal(err)
	}
	c.call("GET", path, "", 409)
	if err := runReportJob(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	if err := db.QueryRow(t.Context(), "SELECT count(*) FROM manager_report_jobs WHERE file IS NOT NULL OR state<>'expired'").Scan(&n); err != nil || n != 0 {
		t.Fatal("expired workbook retained")
	}
}
func TestReportOwnerAndRoleVersion(t *testing.T) {
	db, admin := fixtureReportAdmin(t)
	ctx := t.Context()
	admin.call("POST", "access/roles", `{"name":"报表岗","permissions":["accounts.read","funds.read","report.read","report.export"],"reason":"汇总"}`, 200)
	admin.call("POST", "access/groups", `{"name":"报表组","role":"报表岗","groups":["自营交易"],"reason":"限定组"}`, 200)
	admin.call("POST", "access/users", `{"username":"operator01","password":"`+accessPassword+`","enabled":true,"group":"报表组","reason":"测试"}`, 200)
	user := clientFixture{t: t, r: admin.r}
	signInOperator(&user, accessPassword)
	opts := user.call("GET", "reports/options", "", 200).Body.String()
	if strings.Contains(opts, "成交报表") || strings.Contains(opts, "量化策略") || !strings.Contains(opts, "自营交易") {
		t.Fatal("catalog leaked")
	}
	q := reportTestQuery(reportKinds[0])
	q.From = tradeDay
	q.To = tradeDay
	result := readReport(&user, q)
	if result.Total != 3 {
		t.Fatalf("wrong group count %d", result.Total)
	}
	q.Filters["account"] = "8001002"
	user.call("POST", "reports/query", bulkBody(t, reportRequest{Query: q}), 403)
	delete(q.Filters, "account")
	user.call("POST", "reports/query", bulkBody(t, reportRequest{Query: reportTestQuery(reportKinds[3])}), 403)
	job := testReportJob(&user, q, 200)
	if err := runReportJob(ctx, db); err != nil {
		t.Fatal(err)
	}
	path := "reports/jobs/" + job.ID + "/download"
	user.call("GET", path, "", 200)
	admin.call("GET", path, "", 404)
	if len(jobsFor(&admin)) != 0 {
		t.Fatal("foreign jobs leaked")
	}
	if _, err := db.Exec(ctx, "UPDATE manager_accounts SET group_name='量化策略' WHERE id='8001001'"); err != nil {
		t.Fatal(err)
	}
	user.call("GET", path, "", 404)
	next := testReportJob(&user, q, 200)
	if err := runReportJob(ctx, db); err != nil {
		t.Fatal(err)
	}
	if _, err := db.Exec(ctx, "UPDATE manager_roles SET version=version+1 WHERE name='报表岗'"); err != nil {
		t.Fatal(err)
	}
	user.signInWith("operator01", accessPassword+"-changed")
	user.call("GET", "reports/jobs/"+next.ID+"/download", "", 404)
	if len(jobsFor(&user)) != 0 {
		t.Fatal("old grants retained")
	}
}

func TestReportQuotaAndExpiry(t *testing.T) {
	db, c := fixtureReportAdmin(t)
	ctx := t.Context()
	q := reportTestQuery(reportKinds[0])
	for range 3 {
		testReportJob(&c, q, 200)
	}
	testReportJob(&c, q, 429)
	if _, err := db.Exec(ctx, "UPDATE manager_report_jobs SET state='running',started_at=now()-interval '3 minutes' WHERE id=1;UPDATE manager_history SET pnl=pnl+1 WHERE account_id='8001001'"); err != nil {
		t.Fatal(err)
	}
	if err := runReportJob(ctx, db); err != nil {
		t.Fatal(err)
	}
	items := jobsFor(&c)
	if len(items) != 3 || items[0].State != "queued" || items[1].State != "failed" || items[2].State != "failed" || items[2].Error == "" {
		t.Fatalf("timeout or stale queue %+v", items)
	}
	w := reportZipLimit{ctx, &bytes.Buffer{}, 2}
	var limit reportError
	if _, err := w.Write([]byte("123")); !errors.As(err, &limit) {
		t.Fatal("compressed size cap not enforced")
	}
}
func TestReportPlans(t *testing.T) {
	_, c := fixtureReportAdmin(t)
	viewer := clientFixture{t: t, r: c.r}
	viewer.signIn("viewer")
	q := reportTestQuery(reportKinds[1])
	body := bulkBody(t, map[string]any{"query": q, "name": "月度账户"})
	var plan reportPlan
	if err := json.Unmarshal(c.call("POST", "reports/plans", body, 200).Body.Bytes(), &plan); err != nil || !reflect.DeepEqual(plan.Query, q) {
		t.Fatalf("plan changed %+v %v", plan, err)
	}
	c.call("POST", "reports/plans", body, 409)
	if !strings.Contains(c.call("GET", "reports/plans", "", 200).Body.String(), "月度账户") {
		t.Fatal("lost plan")
	}
	viewer.call("DELETE", "reports/plans/"+plan.ID, "", 404)
	c.call("DELETE", "reports/plans/"+plan.ID, "", 200)
	if !strings.Contains(c.call("GET", "reports/plans", "", 200).Body.String(), `"items":[]`) {
		t.Fatal("deleted plan retained")
	}
}

// Opt in to the temporary-sheet spill path independently of normal tests.
func TestReportStreamVolume(t *testing.T) {
	if os.Getenv("MANAGER_REPORT_LOAD_TEST") != "1" {
		t.Skip("set MANAGER_REPORT_LOAD_TEST=1 for 25,000-row workbook")
	}
	db, c := fixtureReportAdmin(t)
	ctx := t.Context()
	_, err := db.Exec(ctx, `INSERT INTO manager_accounts(id,name,group_name,status)
    SELECT (78000000+n)::text,'测试'||n::text,'量化策略','正常' FROM generate_series(1,250) n;
    INSERT INTO manager_history(account_id,trade_day,equity,margin,pnl)
    SELECT (78000000+n)::text,DATE '2025-01-01'+d,100.01,40.00,0.01 FROM generate_series(1,250)n CROSS JOIN generate_series(0,99)d`)
	if err != nil {
		t.Fatal(err)
	}
	q := reportTestQuery(reportKinds[0])
	q.Detail = true
	q.From = "2025-01-01"
	q.To = "2025-04-30"
	job := testReportJob(&c, q, 200)
	start := time.Now()
	if err := runReportJob(ctx, db); err != nil {
		t.Fatal(err)
	}
	meta := jobsFor(&c)[0]
	if meta.ID != job.ID || meta.State != "ready" || meta.Rows != 25000 {
		t.Fatalf("large workbook %+v", meta)
	}
	data := c.call("GET", "reports/jobs/"+job.ID+"/download", "", 200)
	t.Logf("detail rows=%d XLSX bytes=%d elapsed=%s", meta.Rows, data.Body.Len(), time.Since(start))
	book, err := excelize.OpenReader(data.Body)
	if err != nil {
		t.Fatal(err)
	}
	defer book.Close()
	rows, err := book.Rows("统计结果")
	if err != nil {
		t.Fatal(err)
	}
	defer rows.Close()
	count := 0
	for rows.Next() {
		count++
	}
	if err := rows.Error(); err != nil || count != 25001 {
		t.Fatalf("large workbook truncated %d %v", count, err)
	}
}
