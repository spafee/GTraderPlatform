package main

import (
	"encoding/json"
	"net/http"
	"strings"
	"testing"
)

func TestFamilyMarketIOC(t *testing.T) {
	f, q := familyFixture(t)
	a, b := &f.admin, &f.reviewer
	receive := func() {
		t.Helper()
		if err := receivePermissions(t.Context(), f.db); err != nil {
			t.Fatal(err)
		}
	}
	receive()
	q.OrderType, q.Price = "market", ""
	top := marketTop{Sequence: 1, Exchange: q.At, Received: q.At, Bid: "3999", Ask: "4000", BidLots: 5, AskLots: 2}
	q.MarketTop = &top
	body := func(orders ...familyOrder) string { return bulkBody(t, map[string]any{"orders": orders}) }
	check := func(orders ...familyOrder) []familyDecision {
		t.Helper()
		w := a.call("POST", "mandates/family", body(orders...), 200)
		var result struct{ Orders []familyDecision }
		if json.Unmarshal(w.Body.Bytes(), &result) != nil || len(result.Orders) != len(orders) {
			t.Fatal(w.Body.String())
		}
		return result.Orders
	}
	if r := check(q)[0]; !strings.Contains(r.Reason, "委托类型") {
		t.Fatal(r)
	}
	policy := strings.Replace(mandateFixturePolicy, `"limit"`, `"market","sell","closeToday"`, 1)
	for _, id := range submitMandates(t, *a, `["931002"]`, tradeDay, "", `"policy":`+policy, 200) {
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
	}
	receive()
	for _, bad := range []func(*familyOrder){
		func(o *familyOrder) { o.Price = "4000" }, func(o *familyOrder) { o.Cancel = true }, func(o *familyOrder) { o.Filled = 1 },
		func(o *familyOrder) { o.MarketTop = nil }, func(o *familyOrder) { o.OrderType = "limit"; o.Price = "4000" },
		func(o *familyOrder) { o.MarketTop.AskLots = 0 }, func(o *familyOrder) { o.MarketTop.Bid = "4000" },
		func(o *familyOrder) { o.MarketTop.Exchange = "2026-12-25T01:59:58Z" },
	} {
		v, m := q, top
		v.MarketTop = &m
		bad(&v)
		a.call("POST", "mandates/family", body(v), 400)
	}
	a.call("POST", "mandates/family", body(q, q), 400)
	top.Bid = "3999.01"
	if r := check(q)[0]; r.Token != "" || !strings.Contains(r.Reason, "盘口") {
		t.Fatal(r)
	}
	top.Bid = "3999"
	sell, m := q, top
	m.Sequence = 2
	sell.MarketTop = &m
	sell.Offset, sell.Direction, sell.Batch, sell.Lots = "closeToday", "sell", 2, 2
	rows := check(q, sell)
	if r := rows[0]; r.Executed != 2 || r.Cancelled != 3 || r.Working != 0 || r.IOCPrice != "4000" || r.Remaining != "759520.00" {
		t.Fatal(r)
	}
	if r := rows[1]; r.Executed != 2 || r.Cancelled != 0 || r.Working != 0 || r.IOCPrice != "3999" || r.Realized != "-600.00" || r.Released != "240000.00" {
		t.Fatal(r)
	}
	// Check the original quantity, even if only two lots can fill.
	oversized := q
	oversized.Lots = 9
	if r := check(oversized)[0]; r.Token != "" || r.Executed != 0 || r.Cancelled != 0 || !strings.Contains(r.Reason, "额度不足") {
		t.Fatal(r)
	}
	compiled := q
	if !compiled.resolveMarketOrder() || !compiled.validMarketReplay() {
		t.Fatal("valid market snapshot refused")
	}
	compiled.Filled++
	if compiled.validMarketReplay() {
		t.Fatal("changed market result accepted")
	}
	sign := approveSplitTrader(t, a, b, q.Account)
	dsn := fixtureDSN(t, f.db)
	run := func(replay string) string {
		t.Helper()
		trade, stop := splitProcess(t, dsn, "trader")
		defer stop()
		client := clientFixture{t: t, r: trade, cookie: a.cookie}
		var session struct{ Token, Book string }
		login := client.call("POST", "trader/login", sign(), 200)
		if json.Unmarshal(login.Body.Bytes(), &session) != nil || session.Token == "" {
			t.Fatal("login")
		}
		client.r = http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			r.Header.Set("Authorization", "Bearer "+session.Token)
			r.Header.Set("X-Trading-Book", session.Book)
			r.Header.Set("X-Order-Request", r.URL.Query().Get("ref"))
			trade.ServeHTTP(w, r)
		})
		receipt := client.call("POST", "trader/simulate?ref=original", body(q), 200).Body.String()
		if !strings.Contains(receipt, `"remaining":"759520.00"`) || replay != "" && receipt != replay {
			t.Fatal(receipt)
		}
		verify := func(floating, equity string) {
			t.Helper()
			path := "mandates/trading-book?day=" + tradeDay + "&account=" + q.Account
			var book struct {
				Rows []struct {
					Floating, DynamicEquity, RiskPercent, ValuationWarning string
					Positions                                              []positionPicture
				}
			}
			w := client.call("GET", path, "", 200)
			if json.Unmarshal(w.Body.Bytes(), &book) != nil || len(book.Rows) != 1 {
				t.Fatal("missing simulated book")
			}
			row := book.Rows[0]
			if row.Floating != floating || row.DynamicEquity != equity || row.RiskPercent == "" || row.ValuationWarning != "" {
				t.Fatal(row)
			}
			if floating != "0.00" && (len(row.Positions) != 1 || row.RiskPercent != "24.0259" || row.Positions[0].MarkPrice != "3999" || row.Positions[0].MarkTime != top.Exchange || row.Positions[0].Floating != floating) {
				t.Fatal(row.Positions)
			}
		}
		verify("-600.00", "998920.00")
		client.call("POST", "trader/simulate?ref=duplicate", body(q), 409)
		changed, depth := q, top
		depth.AskLots = 1
		changed.MarketTop = &depth
		client.call("POST", "trader/simulate?ref=original", body(changed), 409)
		if replay != "" {
			sell.Batch = 1
			if out := client.call("POST", "trader/simulate?ref=close", body(sell), 200).Body.String(); !strings.Contains(out, `"realized":"-600.00"`) {
				t.Fatal(out)
			}
			verify("0.00", "998440.12")
		}
		return receipt
	}
	run(run(""))
}
