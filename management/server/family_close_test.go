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
			// IDs are JSON strings, but ordering must stay numeric across 9 -> 10.
			if latest := decodePortfolio[familyReport](t, a.call("GET", url, "", 200)).Counters[0]; latest.ID != c.ID {
				t.Fatalf("latest check %s after %s", latest.ID, c.ID)
			}
		}
	}
	if old != "" {
		send(b, "confirm", "", old, 409)
	}
	good := c.Template
	for _, m := range []string{"EX0", "EX1"} {
		var lots, h, p, fee, opened, today, yesterday, margin string
		for _, l := range r.Books {
			if l.Market == m {
				lots = closeAdd(lots, l.Bill.ClosingLots)
				h = closeAdd(h, l.Bill.HoldingPnL)
				p = closeAdd(p, l.Bill.ClosePnL)
				fee = closeAdd(fee, l.Bill.ExchangeCost)
				opened = closeAdd(opened, l.Bill.Opened)
				today = closeAdd(today, l.Bill.CloseToday)
				yesterday = closeAdd(yesterday, l.Bill.CloseYesterday)
				margin = closeAdd(margin, l.ExchangeMargin)
			}
		}
		good = strings.Replace(good, ",,,,,,,,,,,\n", ","+strings.Join([]string{lots, h, p, fee, opened, today, yesterday, margin}, ",")+",,,\n", 1)
	}
	m := r.Masters[0].Bill
	closing := closeAdd("1200000", closeAdd(closeAdd(m["holdingPnl"], m["closePnl"]), negateAmount(m["exchangeCost"])))
	good = strings.Replace(good, ",,,,,,,,,,,\n", ",,,,,,,,,1000000,200000,"+closing+"\n", 1)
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
	rows := strings.Split(good, "\n")
	fields := strings.Split(rows[1], ",")
	for i, label := range []string{"开仓手数", "平今手数", "平昨手数", "交易所保证金"} {
		k := 12 + i
		edited := append([]string{}, fields...)
		edited[k] = closeAdd(fields[k], "1")
		send(a, "submit", strings.Replace(good, rows[1], strings.Join(edited, ","), 1), c.Snapshot, 200)
		if len(c.Differences) != 1 || !strings.Contains(c.Differences[0], label) {
			t.Fatal(label, c.Differences)
		}
		send(b, "confirm", "", c.Snapshot, 409)
		for _, invalid := range []string{"", "-1"} {
			edited[k] = invalid
			send(a, "submit", strings.Replace(good, rows[1], strings.Join(edited, ","), 1), c.Snapshot, 400)
		}
	}
	send(a, "submit", good, c.Snapshot, 200)
	send(a, "confirm", "", c.Snapshot, 403)
	send(b, "confirm", "", c.Snapshot, 200)
	if c.Reviewer == "" {
		t.Fatal("missing review")
	}
	return c.Snapshot
}

func TestFamilyCurrencyAndSharedCounter(t *testing.T) {
	bill := &dailyStatement{Opening: "9007199254740993.01", HoldingPnL: "-0.01", ClosePnL: "0.00", Fee: "1.00", ExchangeCost: "0.25", Margin: "5.00", Balance: "9007199254740992.00", Available: "9007199254740987.00", ClosingLots: "2", Opened: "4", CloseToday: "1", CloseYesterday: "2"}
	r := familyReport{Day: "2026-12-25"}
	for _, v := range [][3]string{{"10", "10", "CNY"}, {"10", "11", "CNY"}, {"10", "11", "USD"}, {"20", "21", "CNY"}} {
		r.Books = append(r.Books, closingBook{Master: v[0], Account: v[1], Market: "EX", Contract: v[2] + "01", Currency: v[2], Counter: "C1", External: "0001", ExchangeMargin: "2.01", Bill: bill})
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
		if k[7] == "CNY" && ((k[5] == "TOTAL" && v[0] != "-0.78") || (k[5] == "EX" && (v[0] != "6" || v[3] != "0.75" || v[4] != "12" || v[5] != "3" || v[6] != "6" || v[7] != "6.03"))) {
			t.Fatal(k, v)
		}
	}
}

func TestFamilyExchangeMargin(t *testing.T) {
	card := revisionFixtureCard(t, "2026-12-24", "99", "100")
	company := sampleRate("margin", "account", card.Snapshot.Account, "35")
	company.Start = "2026-12-24"
	card.Snapshot.Rules = append(card.Snapshot.Rules, rateCandidate{"6", company})
	customer, e := card.Snapshot.marginPerLot(card.overnight("100"))
	if e != nil || customer.FloatString(2) != "35.00" {
		t.Fatal(customer, e)
	}
	if x, e := clearingMargin(card, "3"); e != nil || x != "60.00" {
		t.Fatal(x, e)
	}
	card.Snapshot.Rules[1].Rule.Percent = "0.005"
	if x, e := clearingMargin(card, "3"); e != nil || x != "0.02" {
		t.Fatal(x, e)
	}
	if x, e := clearingMargin(card, "0"); e != nil || x != "0.00" {
		t.Fatal(x, e)
	}
	card.Snapshot.Rules = card.Snapshot.Rules[2:]
	if _, e := clearingMargin(card, "3"); e == nil {
		t.Fatal("customer margin substituted for missing exchange basis")
	}
}

func TestFamilyPeriodPrecision(t *testing.T) {
	original := dailyStatement{HoldingPnL: "9007199254740993.01", ClosePnL: "-4.00", Fee: "0.01", CompanyIncome: "0.00", ExchangeCost: "0.01"}
	current := original
	current.Fee = "0.02"
	current.CompanyIncome = "0.01"
	r := periodReport{Group: "counter"}
	index := map[[2]string]*periodGroup{}
	for _, day := range []string{"2026-12-24", "2026-12-25"} {
		d := familyReport{Day: day, Counters: []*counterClose{{Code: "CT", ID: "1", Differences: []string{"cash", "margin"}}}}
		for _, ccy := range []string{"CNY", "USD"} {
			d.Books = append(d.Books, closingBook{Account: "A", Master: "M", Counter: "CT", Currency: ccy, Version: "2", Bill: &current, first: &original})
		}
		r.include(d, index)
	}
	if len(r.Groups) != 2 || len(r.Checks) != 2 || *r.Checks[0].Differences != 2 || r.Groups[0].Amounts["net"] != "18014398509481977.98" || r.Groups[1].Amounts["change"] != "-0.02" {
		t.Fatal(r.Groups, r.Checks)
	}
}
