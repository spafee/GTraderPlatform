package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestFamilyIntradayClose(t *testing.T) {
	f, open := familyFixture(t)
	a, b := &f.admin, &f.reviewer
	grant := func(extra string) {
		t.Helper()
		policy := strings.Replace(mandateFixturePolicy, `"deposit"`, `"deposit","sell","close"`+extra, 1)
		for _, id := range submitMandates(t, *a, `["931002"]`, tradeDay, "", `"policy":`+policy, 200) {
			b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
		}
		if err := receivePermissions(t.Context(), f.db); err != nil {
			t.Fatal(err)
		}
	}
	check := func(orders ...familyOrder) []familyDecision {
		t.Helper()
		w := a.call("POST", "mandates/family", bulkBody(t, map[string]any{"orders": orders}), 200)
		var result struct{ Orders []familyDecision }
		if json.Unmarshal(w.Body.Bytes(), &result) != nil || len(result.Orders) != len(orders) {
			t.Fatal(w.Body.String())
		}
		return result.Orders
	}
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	open.Filled = open.Lots
	close := open
	close.Direction, close.Offset, close.Batch = "sell", "close", 2
	grant("")
	if r := check(open, close)[1]; !strings.Contains(r.Reason, "平今") {
		t.Fatal(r)
	}
	grant(`,"closeToday"`)
	if r := check(open, close)[1]; !strings.Contains(r.Reason, "未核准") {
		t.Fatal(r)
	}
	grant(`,"closeToday","todayFirst"`)
	close.Offset = "closeToday"
	close.Batch = 1
	if r := check(open, close)[1]; !strings.Contains(r.Reason, "可平") {
		t.Fatal(r)
	}
	close.Batch = 2
	close.Price = "4010"
	r := check(open, close)[1]
	if r.Token != "2" || r.Position != 0 || r.Released != "600000.00" || r.Realized != "15000.00" || r.FilledFee != "1203.00" || r.Remaining != "1012597.00" {
		t.Fatal(r)
	}
	close.Filled = 2
	close.Cancel = true
	later := close
	later.Lots, later.Filled, later.Cancel = 3, 3, false
	later.Trader = "T03"
	blocked := later
	later.Batch = 3
	later.Price = "3990"
	out := check(open, close, blocked, later)
	if out[1].Released != "240000.00" || out[1].Realized != "6000.00" || out[1].Cancelled != 3 || out[2].Token != "" || !strings.Contains(out[2].Reason, "可平") || out[3].Realized != "-9000.00" || out[3].Position != 0 {
		t.Fatal(out)
	}
	special := sampleRate("fee", "account", open.Account, "0.03")
	special.Action = "closeToday"
	id := submitRate(t, a, []rateRule{special}, 200)
	b.call("POST", "rates/"+id+"/review", `{"decision":"approved","reason":"平今差异费率"}`, 200)
	open.Direction = "sell"
	later.Direction, later.Offset, later.Filled, later.Lots, later.Batch = "buy", "close", 5, 5, 2
	if r := check(open, later)[1]; r.Realized != "15000.00" || r.Position != 0 || r.FilledFee != "2394.00" || r.Quote.Fee.Company == nil || r.Quote.Fee.Company.Batch != id {
		t.Fatal(r)
	}
}
