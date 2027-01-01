package main

import (
	"strings"
	"testing"
)

func verifyFamilyClose(t *testing.T, a, b *clientFixture, url string, version int, old string) string {
	t.Helper()
	r := decodePortfolio[familyReport](t, a.call("GET", url, "", 200))
	if len(r.Masters) != 1 || len(r.Accounts) != 2 || len(r.Counters) != 1 || len(r.Books) != 4 || r.Masters[0].Count != 4 || r.Masters[0].Bill == nil {
		t.Fatalf("incomplete %+v", r.Books)
	}
	for k, x := range r.Masters[0].Bill {
		if x != closeAdd(r.Accounts[0].Bill[k], r.Accounts[1].Bill[k]) {
			t.Fatal(k, x)
		}
	}
	c := r.Counters[0]
	if c.Snapshot == "" || version == 3 && (!c.Stale || c.Reviewer != "" || old == c.Snapshot) {
		t.Fatal("stale review", c)
	}
	send := func(who *clientFixture, act, raw, snap string, code int) {
		out := who.call("POST", portfolioAPI+"/families", bulkBody(t, closeAction{Day: r.Day, Action: act, Counter: c.Code, Snapshot: snap, Previous: c.ID, CSV: raw, Reason: "逐笔核对"}), code)
		if code == 200 {
			c = decodePortfolio[familyReport](t, out).Counters[0]
		}
	}
	if old != "" {
		send(b, "confirm", "", old, 409)
	}
	good := c.Template
	for _, m := range []string{"EX0", "EX1"} {
		var lots, h, p, fee string
		for _, l := range r.Books {
			if l.Market == m {
				lots = closeAdd(lots, l.Bill.ClosingLots)
				h = closeAdd(h, l.Bill.HoldingPnL)
				p = closeAdd(p, l.Bill.ClosePnL)
				fee = closeAdd(fee, l.Bill.ExchangeCost)
			}
		}
		good = strings.Replace(good, ",,,,,,,\n", ","+strings.Join([]string{lots, h, p, fee}, ",")+",,,\n", 1)
	}
	m := r.Masters[0].Bill
	closing := closeAdd("1200000", closeAdd(closeAdd(m["holdingPnl"], m["closePnl"]), negateAmount(m["exchangeCost"])))
	good = strings.Replace(good, ",,,,,,,\n", ",,,,,1000000,200000,"+closing+"\n", 1)
	send(a, "submit", strings.Replace(good, ",200000,", ",200001,", 1), c.Snapshot, 200)
	if len(c.Differences) != 1 || !strings.Contains(c.Differences[0], "资金变动") {
		t.Fatal("missed broker cash movement")
	}
	send(a, "submit", strings.Replace(good, "000123", "123", 1), c.Snapshot, 400)
	send(a, "submit", strings.Replace(good, ",CNY,", ",CNY,9", 1), c.Snapshot, 200)
	if len(c.Differences) != 1 {
		t.Fatal(c)
	}
	send(b, "confirm", "", c.Snapshot, 409)
	send(a, "submit", good, c.Snapshot, 200)
	send(a, "confirm", "", c.Snapshot, 403)
	send(b, "confirm", "", c.Snapshot, 200)
	if c.Reviewer == "" {
		t.Fatal("missing review")
	}
	return c.Snapshot
}

func TestFamilyCurrencyAndSharedCounter(t *testing.T) {
	bill := &dailyStatement{Opening: "9007199254740993.01", HoldingPnL: "-0.01", ClosePnL: "0.00", Fee: "1.00", ExchangeCost: "0.25", Margin: "5.00", Balance: "9007199254740992.00", Available: "9007199254740987.00", ClosingLots: "2"}
	r := familyReport{Day: "2026-12-25"}
	for _, v := range [][3]string{{"10", "10", "CNY"}, {"10", "11", "CNY"}, {"10", "11", "USD"}, {"20", "21", "CNY"}} {
		r.Books = append(r.Books, closingBook{Master: v[0], Account: v[1], Market: "EX", Contract: v[2] + "01", Currency: v[2], Counter: "C1", External: "0001", Bill: bill})
	}
	if err := r.group(); err != nil {
		t.Fatal(err)
	}
	if len(r.Accounts) != 4 || len(r.Masters) != 3 || r.Masters[0].Bill["opening"] != "18014398509481986.02" || r.Masters[0].Bill["holdingPnl"] != "-0.02" || len(r.Counters) != 1 {
		t.Fatal("double count, currency mixing or lost precision")
	}
	c := r.Counters[0]
	if err := c.compare(c.Template); err == nil {
		t.Fatal("absent amounts treated as zero")
	}
	if err := c.compare("wrong"); err == nil {
		t.Fatal("wrong header")
	}
	for k, v := range c.expected {
		if k[7] == "CNY" && ((k[5] == "TOTAL" && v[0] != "-0.78") || (k[5] == "EX" && (v[0] != "6" || v[3] != "0.75"))) {
			t.Fatal(k, v)
		}
	}
}
