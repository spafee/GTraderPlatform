package main

import (
	"bytes"
	"testing"

	"github.com/xuri/excelize/v2"
)

func verifyDeskWorkbook(t *testing.T, data []byte, pin string) {
	t.Helper()
	b, err := excelize.OpenReader(bytes.NewReader(data))
	if err != nil {
		t.Fatal(err)
	}
	defer b.Close()
	for _, cell := range []struct{ sheet, addr, want string }{{"统计口径", "B2", pin}, {"分组汇总", "B2", "3"}, {"分组汇总", "C2", "4"}, {"分组汇总", "G2", "-960.00"}, {"成交明细", "E2", "IF2701"}, {"成交明细", "F2", "CN01"}, {"成交明细", "L2", "960.00"}} {
		if got, err := b.GetCellValue(cell.sheet, cell.addr); err != nil || got != cell.want {
			t.Fatal(cell, got, err)
		}
	}
}

func TestPerformanceExportIntegrity(t *testing.T) {
	db, c := fixtureReportAdmin(t)
	q := reportQuery{Kind: performanceKind, From: tradeDay, To: tradeDay, Groups: []string{"counter"}, Filters: map[string]string{"master": "931001", "currency": "CNY"}, Period: "day"}
	if _, err := q.exportKind(principal{Role: "operator", Permissions: accessPermissions, AllAccounts: true}); err != errScope {
		t.Fatal(err)
	}
	viewer := clientFixture{t: t, r: c.r}
	viewer.signIn("viewer")
	viewer.call("POST", "mandates/trading-book/export", "{}", 403)
	src := &performanceSource{Pin: "first", Rows: []deskPerformance{
		{performanceKey: performanceKey{Counter: "CN", CounterVersion: "1"}, Lines: 1, Executed: 2, Realized: "9007199254740993.00", Fee: "0.01", Net: "9007199254740992.99"},
		{performanceKey: performanceKey{Counter: "CN", CounterVersion: "1"}, Lines: 2, Executed: 3, Realized: "2.00", Fee: "0.40", Net: "1.60"},
		{performanceKey: performanceKey{Counter: "CN", CounterVersion: "2"}, Lines: 1, Executed: 1, Realized: "0.00", Fee: "0.01", Net: "-0.01"},
	}}
	rev, err := fundDigest(q, src)
	if err != nil {
		t.Fatal(err)
	}
	c.call("POST", "reports/jobs", bulkBody(t, map[string]any{"query": q, "revision": rev}), 400)
	job := queuedReport{ID: "123", Owner: "admin", Query: q, Revision: rev, Source: src}
	data, n, err := job.performanceWorkbook(t.Context())
	if err != nil || n != 5 {
		t.Fatal(n, err)
	}
	book, err := excelize.OpenReader(bytes.NewReader(data))
	if err != nil {
		t.Fatal(err)
	}
	defer book.Close()
	for col, want := range map[string]string{"A2": "CN · v1", "A3": "CN · v2", "G2": "9007199254740994.59", "B2": "3", "C2": "5"} {
		if got, err := book.GetCellValue("分组汇总", col); err != nil || got != want {
			t.Fatal(col, got, err)
		}
	}
	src.Rows[0].Fee = "0.00"
	if _, _, err = job.performanceWorkbook(t.Context()); err != errReportChanged {
		t.Fatal(err)
	}
	var count int
	if err = db.QueryRow(t.Context(), "SELECT count(*) FROM manager_report_jobs").Scan(&count); err != nil || count != 0 {
		t.Fatal(count, err)
	}
}
