package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestLastTradeDay(t *testing.T) {
	f, q := familyFixture(t)
	c := &f.admin
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	const old = `{"code":"IF2701","product":"IF","expires":"2027-01-15","multiplier":"300","tick":"0.2"}`
	fields := func(day string) string { return strings.TrimSuffix(old, "}") + `,"lasttrade":"` + day + `"}` }
	check := func(state string, allowed bool) {
		t.Helper()
		s := openingScenario{Account: q.Account, Trader: q.Trader, Day: q.Day, Contract: q.Contract, Price: q.Price, At: q.At}
		w := c.call("POST", "mandates/preopen", bulkBody(t, s), 200)
		var report openingReport
		if err := json.Unmarshal(w.Body.Bytes(), &report); err != nil {
			t.Fatal(err)
		}
		checks := map[string]string{}
		for _, i := range report.Items {
			checks[i.Item] = i.State
		}
		if checks["最后交易日"] != state || (checks["一手买开试算"] == "ok") != allowed {
			t.Fatal(w.Body)
		}
		w = c.call("POST", "mandates/family", bulkBody(t, map[string]any{"orders": []familyOrder{q}}), 200)
		var result struct{ Orders []familyDecision }
		if err := json.Unmarshal(w.Body.Bytes(), &result); err != nil || len(result.Orders) != 1 {
			t.Fatal(w.Body)
		}
		r := result.Orders[0]
		if allowed && r.Receipt == "" || !allowed && (r.Receipt != "" || !strings.Contains(r.Reason, "最后交易日")) {
			t.Fatal(w.Body)
		}
	}
	check("review", true)
	refSave(c, "contract", 1, fields("2027-01-16"), 400)
	refSave(c, "contract", 1, fields("2026-02-29"), 400)
	refSave(c, "contract", 1, fields(q.Day), 200)
	check("ok", true)
	refSave(c, "contract", 2, fields("2026-12-24"), 200)
	refSave(c, "contract", 3, old, 400)
	check("blocked", false)
	for _, format := range []string{"csv", "xlsx"} {
		file := c.call("GET", "ops/contract/export?code=IF2701&format="+format, "", 200)
		rows, err := bulkDecode(opsTables["contract"], format, file.Body.Bytes(), "核对最后交易日")
		if err != nil || len(rows) != 1 || rows[0].Fields["lasttrade"] != "2026-12-24" {
			t.Fatal(format, rows, err)
		}
		_, changes := previewFile(t, c, "contract", format, file.Body.Bytes())
		if len(changes) != 0 {
			t.Fatal(changes)
		}
	}
	w := c.call("GET", "ops/contract?lasttrade=2026-12-24", "", 200)
	if !strings.Contains(w.Body.String(), `"expires":"2027-01-15"`) || !strings.Contains(w.Body.String(), `"lasttrade":"2026-12-24"`) {
		t.Fatal(w.Body)
	}
	refSave(c, "contract", 3, fields(""), 200)
	check("review", true)
}

func TestLastTradeUpgrade(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	if _, err := db.Exec(ctx, "ALTER TABLE manager_ops_contract DROP COLUMN lasttrade; UPDATE manager_installation SET version=20"); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 2; i++ {
		if err := initialize(ctx, db); err != nil {
			t.Fatal(err)
		}
		var ok bool
		if err := db.QueryRow(ctx, "SELECT lasttrade IS NULL AND expires='2027-01-15' FROM manager_ops_contract WHERE code='IF2701'").Scan(&ok); err != nil || !ok {
			t.Fatal(ok, err)
		}
	}
}
