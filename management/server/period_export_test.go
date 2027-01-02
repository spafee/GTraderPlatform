package main

import (
	"bytes"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5/pgxpool"
	"github.com/xuri/excelize/v2"
)

func periodJob(c *clientFixture, revision string, status int) reportJob {
	c.t.Helper()
	q := reportQuery{Kind: "familyPeriod", From: "2026-12-24", To: "2026-12-25", Period: "day", Groups: []string{"master"}}
	w := c.call("POST", "reports/jobs", bulkBody(c.t, map[string]any{"query": q, "revision": revision}), status)
	if status != 200 {
		return reportJob{}
	}
	return decodePortfolio[reportJob](c.t, w)
}

func TestPeriodExport(t *testing.T) {
	db, c := fixtureReportAdmin(t)
	w := c.call("GET", portfolioAPI+"/period?from=2026-12-24&to=2026-12-25&group=master", "", 200)
	stamp := decodePortfolio[struct{ Revision string }](t, w)
	if len(stamp.Revision) != 64 {
		t.Fatal("missing version")
	}
	periodJob(&c, "invalid", 400)
	viewer := clientFixture{t: t, r: c.r}
	viewer.signIn("viewer")
	periodJob(&viewer, stamp.Revision, 403)
	job := periodJob(&c, strings.Repeat("a", 64), 200)
	if err := runReportJob(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	if items := jobsFor(&c); len(items) != 1 || items[0].State != "failed" {
		t.Fatal(items)
	}
	c.call("GET", "reports/jobs/"+job.ID+"/download", "", 409)
}

func verifyPeriodExport(t *testing.T, db *pgxpool.Pool, c *clientFixture, r periodReport) {
	t.Helper()
	job := periodJob(c, r.Revision, 200)
	if err := runReportJob(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	file := c.call("GET", "reports/jobs/"+job.ID+"/download", "", 200)
	book, err := excelize.OpenReader(bytes.NewReader(file.Body.Bytes()))
	if err != nil {
		t.Fatal(err)
	}
	defer book.Close()
	for sheet, n := range map[string]int{"分组汇总": 2, "账簿明细": 9, "柜台核对": 3} {
		rows, err := book.GetRows(sheet)
		if err != nil || len(rows) != n {
			t.Fatalf("%s %v %v", sheet, rows, err)
		}
	}
	for _, a := range []struct{ sheet, cell, want string }{{"分组汇总", "F2", r.Groups[0].Amounts["net"]}, {"账簿明细", "B2", r.Groups[0].Lines[0].Stream}, {"柜台核对", "D2", ""}, {"柜台核对", "D3", "0"}, {"统计口径", "B2", r.Revision}} {
		if v, err := book.GetCellValue(a.sheet, a.cell); err != nil || v != a.want {
			t.Fatal(a, v, err)
		}
	}
}

func TestPeriodExportScopeAndPrecision(t *testing.T) {
	q := reportQuery{Kind: periodKind, From: "2026-12-25", To: "2026-12-25", Groups: []string{"account"}, Period: "day"}
	p := principal{Permissions: accessPermissions, Role: "operator"}
	if _, err := q.exportKind(p); err != errScope {
		t.Fatal(err)
	}
	p.AllAccounts = true
	if _, err := q.exportKind(p); err != nil {
		t.Fatal(err)
	}
	p.Permissions = []string{"report.read", "report.export", "accounts.read", "funds.read", "settlement.read", "trades.read"}
	if _, err := q.exportKind(p); err != errScope {
		t.Fatal(err)
	}
	q.Filters = map[string]string{"account": "8001001"}
	if _, err := q.exportKind(principal{AllAccounts: true, Role: "admin"}); err == nil {
		t.Fatal("ignored filter")
	}
	r := periodReport{Group: "account", Groups: []*periodGroup{{Target: "000001", Currency: "CNY", Missing: 1, Lines: []periodLine{{Stream: "00000001234567890123456789", Amounts: moneyFields{"net": "9007199254740993.01"}}, {Issue: "缺少核验版本"}}}}}
	data, n, err := r.workbook(t.Context(), "12")
	if err != nil || n != 3 {
		t.Fatal(n, err)
	}
	book, err := excelize.OpenReader(bytes.NewReader(data))
	if err != nil {
		t.Fatal(err)
	}
	defer book.Close()
	for cell, want := range map[string]string{"B2": "00000001234567890123456789", "K2": "9007199254740993.01", "K3": "", "J3": "缺少核验版本"} {
		if got, err := book.GetCellValue("账簿明细", cell); err != nil || got != want {
			t.Fatal(cell, got, err)
		}
	}
	if got, err := book.GetCellValue("分组汇总", "F2"); err != nil || got != "" {
		t.Fatal(got, err)
	}
}
