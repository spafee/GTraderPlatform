package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestNativeReports(t *testing.T) {
	db := verifiedBusinessDB(t)
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	for key, count := range map[string]int{"runFills": 428, "runOrders": 320, "runCosts": 320, "runPositions": 16, "runBalances": 8} {
		q := reportQuery{Kind: key, From: "2026-12-24", To: "2026-12-25", Groups: []string{"account", "term"}, Filters: map[string]string{}, Period: "day"}
		if out := readReport(&admin, q); out.Total != 8 || out.Revision == "" {
			t.Fatal(key, out)
		}
		q.Detail = true
		if out := readReport(&admin, q); out.Total != count {
			t.Fatal(key, out.Total)
		}
		q.Filters["account"] = "10"
		if out := readReport(&admin, q); out.Total != map[string]int{"runFills": 216, "runOrders": 160, "runCosts": 160, "runPositions": 8, "runBalances": 4}[key] {
			t.Fatal(key, out.Total)
		}
		job := testReportJob(&admin, q, 200)
		if err := runReportJob(t.Context(), db); err != nil {
			t.Fatal(err)
		}
		admin.call("GET", "reports/jobs/"+job.ID+"/download", "", 200)
	}
	viewer := clientFixture{t: t, r: admin.r}
	viewer.signIn("viewer")
	viewer.call("GET", "run/accounts", "", 200)
	if strings.Contains(viewer.call("GET", "reports/options", "", 200).Body.String(), "runCosts") {
		t.Fatal("unexpected costs grant")
	}
}

func TestNativePagesAndExports(t *testing.T) {
	db := verifiedBusinessDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	var result struct {
		Cut   string
		Items [][]*string
	}
	base := "run/business?page=ledger&basis=business"
	if err := json.Unmarshal(c.call("GET", base, "", 200).Body.Bytes(), &result); err != nil || len(result.Items) != 50 {
		t.Fatal(err)
	}
	uri := "run/business/export?page=ledger&cut=" + result.Cut
	csv := c.call("GET", uri, "", 200).Body.String()
	if !strings.Contains(csv, "委托号") || !strings.Contains(csv, "手续费") {
		t.Fatal("empty exported ledger")
	}
	c.call("GET", "run/business/export?page=ledger", "", 409)
	c.call("GET", base+"&day=abc", "", 400)
	if !strings.Contains(c.call("GET", base+"&day=2010-01-01", "", 200).Body.String(), `"items":[]`) {
		t.Fatal("date filter")
	}
	if _, err := db.Exec(t.Context(), "UPDATE manager_v2_checks SET captured_at=captured_at+interval '1 second'"); err != nil {
		t.Fatal(err)
	}
	for _, path := range []string{base, uri, "run/records?basis=business", "run/accounts"} {
		c.call("GET", path, "", 409)
	}
	c.call("GET", "run/records", "", 200)
}
