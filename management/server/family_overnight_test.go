package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestFamilyOvernight(t *testing.T) {
	f, q := familyFixture(t)
	a, b := &f.admin, &f.reviewer
	receive := func() {
		t.Helper()
		if err := receivePermissions(t.Context(), f.db); err != nil {
			t.Fatal(err)
		}
	}
	receive()
	run := func(orders ...familyOrder) []familyDecision {
		t.Helper()
		w := a.call("POST", "mandates/family", bulkBody(t, map[string]any{"orders": orders}), 200)
		var res struct{ Orders []familyDecision }
		if json.Unmarshal(w.Body.Bytes(), &res) != nil || len(res.Orders) != len(orders) {
			t.Fatal(w.Body.String())
		}
		return res.Orders
	}
	q.Overnight = true
	q.Filled = q.Lots
	if r := run(q)[0]; r.Token != "" || !strings.Contains(r.Reason, "隔夜持仓未授权") {
		t.Fatal(r)
	}
	policy := strings.Replace(mandateFixturePolicy, `"deposit"`, `"deposit","overnight","sell","closeToday"`, 1)
	for _, id := range submitMandates(t, *a, `["931002"]`, tradeDay, "", `"policy":`+policy, 200) {
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
	}
	receive()
	m := sampleRate("margin", "account", q.Account, "15")
	fee := sampleRate("fee", "account", q.Account, "0.04")
	m.Holding, fee.Holding = "night", "night"
	id := submitRate(t, a, []rateRule{m, fee}, 200)
	b.call("POST", "rates/"+id+"/review", `{"decision":"approved","reason":"隔夜预留费率"}`, 200)
	day := q
	day.Overnight = false
	if r := run(day)[0]; r.FilledMargin != "600000.00" || r.FilledFee != "1200.00" {
		t.Fatal(r)
	}
	if r := run(q)[0]; r.FilledMargin != "900000.00" || r.FilledFee != "3000.00" || r.Remaining != "97000.00" {
		t.Fatal(r)
	}
	q.Lots, q.Filled = 3, 3
	day.Lots, day.Filled = 2, 2
	close := q
	close.Direction, close.Offset, close.Batch = "sell", "closeToday", 2
	if r := run(q, day, close)[2]; r.Token != "" || !strings.Contains(r.Reason, "仅适用于开仓") {
		t.Fatal(r)
	}
	close.Overnight = false
	close.Lots, close.Filled = 4, 4
	// Opening order controls FIFO even when its holding rate differs.
	if r := run(q, day, close)[2]; r.Released != "660000.00" || r.FilledFee != "960.00" || r.Position != 1 {
		t.Fatal(r)
	}
}
