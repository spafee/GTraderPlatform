package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestFamilyQuantityLimits(t *testing.T) {
	f, q := familyFixture(t)
	a, b := &f.admin, &f.reviewer
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	policy := strings.Replace(mandateFixturePolicy, `"deposit"`, `"deposit","sell","closeToday","strategy"`, 1)
	apply := func(extra string, code int) []string {
		return submitMandates(t, *a, `["931002"]`, tradeDay, "", `"policy":{`+extra+","+policy[1:], code)
	}
	for _, invalid := range []string{`"orderLots":"0"`, `"grossLots":"007"`, `"dayLots":"1000000000"`, `"orderLots":1`, `"orderLots":"1.2"`} {
		apply(invalid, 400)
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
	id := apply(`"orderLots":"4","grossLots":"5","dayLots":"6"`, 200)[0]
	if r := check(q)[0]; r.Token == "" || r.Caps != nil {
		t.Fatal("pending applied", r)
	}
	b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
	if r := check(q)[0]; !strings.Contains(r.Reason, "回执") {
		t.Fatal("missing receipt", r)
	}
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	first := q
	first.Lots, first.Filled, first.Cancel = 4, 3, true
	second := first
	second.Trader, second.Strategy, second.Mode = "T03", "S01", "strategy"
	second.Direction, second.Lots, second.Filled, second.Cancel = "sell", 2, 2, false
	later := second
	later.Batch = 2
	close := later
	close.Offset, close.Lots, close.Filled = "closeToday", 3, 3
	retry := later
	retry.Batch = 3
	one := retry
	one.Lots, one.Filled = 1, 1
	rows := check(q, first, second, later, close, retry, one)
	for i, want := range []string{"单笔", "", "持仓上限", "", "", "当日开仓上限", ""} {
		r := rows[i]
		if r.Caps == nil || r.Caps.GrossLots != "5" || r.Before == nil || (r.Token != "") != (want == "") || !strings.Contains(r.Reason, want) {
			t.Fatalf("row %d: %+v", i, r)
		}
	}
	if *rows[2].Before != (quantityUsage{4, 4}) || *rows[3].Before != (quantityUsage{3, 3}) || *rows[5].Before != (quantityUsage{2, 5}) || rows[6].Position != -3 {
		t.Fatal("usage", rows)
	}
}
