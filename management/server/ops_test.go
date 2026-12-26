package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestOpsValidation(t *testing.T) {
	cases := []struct {
		kind   string
		fields map[string]string
	}{
		{"calendar", map[string]string{"market": "CFFEX", "day": "2026-02-29", "state": "closed", "note": ""}},
		{"fx", map[string]string{"base": "USD", "quote": "USD", "day": "2026-12-25", "rate": "1"}},
		{"fx", map[string]string{"base": "USD", "quote": "CNY", "day": "2026-12-25", "rate": "0.000000001"}},
		{"exchange", map[string]string{"code": "ZT", "name": "测试交易所", "timezone": "Unknown/Unknown"}},
		{"contract", map[string]string{"code": "IF9001", "product": "IF", "expires": "2090-01-14", "multiplier": "2", "tick": "0.00"}},
		{"parameter", map[string]string{"market": "CFFEX", "setting": "maxLots", "day": "2026-12-25", "value": "1.01"}},
		{"parameter", map[string]string{"market": "CFFEX", "setting": "riskAlert", "day": "2026-12-25", "value": "100.00000001"}},
	}
	for _, tc := range cases {
		ch := opsChange{opsRecord{tc.fields, 0}, "fixture"}
		if opsTables[tc.kind].validate(&ch) == "" {
			t.Errorf("accepted invalid %s %v", tc.kind, tc.fields)
		}
	}
}

func TestOpsReferencesAndAudit(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	const path = "ops/exchange"
	const change = `{"fields":{"code":"TEST","name":"离线交易所","timezone":"UTC"},"version":0,"reason":"录入资料"}`
	c.call("GET", path, "", 401)
	c.signIn("viewer")
	c.call("POST", path, change, 403)
	c.call("GET", path, "", 200)
	c.signIn("admin")
	c.call("POST", path, change, 200)
	c.call("POST", path, change, 409)
	c.call("PUT", path, change, 400)
	c.call("GET", path+"?page=0", "", 400)
	c.call("GET", "ops/unknown", "", 404)
	const product = `{"fields":{"code":"XA","market":"TEST","name":"测试品种","currency":"CNY"},"version":0,"reason":"新建"}`
	c.call("POST", "ops/product", strings.Replace(product, "TEST", "MISSING", 1), 400)
	c.call("POST", "ops/product", product, 200)
	reparent := strings.NewReplacer("TEST", "CFFEX", `"version":0`, `"version":1`).Replace(product)
	c.call("PUT", "ops/product", reparent, 409)
	const contract = `{"fields":{"code":"XA2701","product":"XA","expires":"2027-01-20","multiplier":"300","tick":"0.00000001"},"version":0,"reason":"新建合约"}`
	c.call("POST", "ops/contract", contract, 200)
	const fx = `{"fields":{"base":"USD","quote":"EUR","day":"2026-12-25","rate":"0.98765432"},"version":0,"reason":"录入"}`
	c.call("POST", "ops/fx", fx, 200)
	update := strings.NewReplacer("0.98765432", "0.98765433", `"version":0`, `"version":1`).Replace(fx)
	c.call("PUT", "ops/fx", update, 200)
	c.call("PUT", "ops/fx", update, 409)
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	for path, field := range map[string]string{
		"ops/fx?q=USD%20EUR":        `"rate":"0.98765433"`,
		"ops/contract?q=xa2701":     `"tick":"0.00000001"`,
		"ops/product?q=TEST":        `"market":"TEST"`,
		"ops/calendar?q=2026-12-26": `"state":"closed"`,
		"ops/parameter?q=riskAlert": `"value":"65"`,
		"ops/exchange?q=%25":        `"total":0`,
	} {
		w := c.call("GET", path, "", 200)
		if !strings.Contains(w.Body.String(), field) {
			t.Fatalf("%s lacks %s: %s", path, field, w.Body.String())
		}
	}
	var count int
	err := db.QueryRow(t.Context(), `SELECT count(*) FROM manager_audit WHERE username='admin' AND action='修改汇率'
 AND before_value->'fields'->>'rate'='0.98765432' AND after_value->'fields'->>'rate'='0.98765433'`).Scan(&count)
	if err != nil || count != 1 {
		t.Fatalf("audit count %d, %v", count, err)
	}
	// A failed audit must roll back both the value and its version.
	if _, err := db.Exec(t.Context(), "ALTER TABLE manager_audit ADD CONSTRAINT no_updates CHECK (action <> '修改汇率') NOT VALID"); err != nil {
		t.Fatal(err)
	}
	c.call("PUT", "ops/fx", strings.NewReplacer("0.98765433", "1.1", `"version":1`, `"version":2`).Replace(update), 500)
	w := c.call("GET", "ops/fx?q=USD%20EUR", "", 200)
	if !strings.Contains(w.Body.String(), `"rate":"0.98765433"`) || !strings.Contains(w.Body.String(), `"version":2`) {
		t.Fatal(w.Body.String())
	}
}

func TestOpsMarketDayIsolation(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	c.call("GET", "ops/settlement?day=2026-02-29", "", 400)
	c.call("POST", "ops/settlement", "{}", 404)
	c.call("POST", "ops/parameter", `{"fields":{"market":"CFFEX","setting":"riskAlert","day":"2026-12-25","value":"73.00000001"},"version":0,"reason":"新参数"}`, 200)
	c.call("PUT", "ops/calendar", `{"fields":{"market":"CFFEX","day":"2026-12-25","state":"closed","note":"演练"},"version":1,"reason":"仅模拟指定市场休市"}`, 200)
	for _, tc := range []struct{ day, state, alert string }{{"2026-11-01", "", ""}, {"2026-12-24", "open", "65"}, {"2026-12-25", "closed", "73.00000001"}} {
		w := c.call("GET", "ops/settlement?day="+tc.day, "", 200)
		var snapshot struct {
			Day    string
			Frozen bool
			Items  []struct{ Market, State, RiskAlert string }
		}
		if json.Unmarshal(w.Body.Bytes(), &snapshot) != nil || !snapshot.Frozen || snapshot.Day != tc.day || len(snapshot.Items) != 3 {
			t.Fatalf("invalid day %s", w.Body.String())
		}
		first, second := snapshot.Items[0], snapshot.Items[1]
		if first.Market != "CFFEX" || first.State != tc.state || first.RiskAlert != tc.alert {
			t.Fatal(w.Body.String())
		}
		if tc.day == "2026-12-25" && (second.State != "open" || second.RiskAlert != "65") {
			t.Fatal("changes leaked into another exchange")
		}
	}
}
