package main

import (
	"encoding/json"
	"testing"
	"time"

	"gtrader/manager/internal/marketwire"
)

func revisionFixtureSource(t *testing.T, c dailyCard, a marketwire.Settlement, next string) revisionSource {
	t.Helper()
	bill, statement, err := calculateRevision(c, a, a.Opening, a.PriorTicks)
	if err != nil {
		t.Fatal(err)
	}
	v := c.View
	return revisionSource{
		Card: c, Bill: bill, Next: next,
		Current: revisionCurrent{Adjustment: "0", Day: v.Day, Version: "1", Mark: v.Mark, RateVersion: v.Version,
			Account: v.Account, Contract: v.Contract, Currency: v.Currency, Group: "组一",
			Statement: statement, Published: true},
	}
}

func revisionFixtureChain(t *testing.T) ([]revisionSource, dailyCard) {
	t.Helper()
	const d1, d2, d3, next = "2026-12-24", "2026-12-25", "2026-12-28", "2026-12-29"
	one := revisionFixtureSource(t, revisionFixtureCard(t, d1, "99", "100"), marketwire.Settlement{
		First: 12, Through: 12, Segments: 1, Opening: 100000, Opened: 2, Lots: 2, Position: 2}, d2)
	two := revisionFixtureSource(t, revisionFixtureCard(t, d2, "100", "104"), marketwire.Settlement{
		First: 13, Through: 14, Segments: 2, Opening: one.Bill.Balance,
		PriorLots: 2, PriorTicks: 100, CloseYesterday: 2, Opened: 2, CloseToday: 1, Lots: 5, Position: 1}, d3)
	three := revisionFixtureSource(t, revisionFixtureCard(t, d3, "104", "101"), marketwire.Settlement{
		First: 15, Through: 16, Segments: 2, Opening: two.Bill.Balance,
		PriorLots: 1, PriorTicks: 104, Position: 1}, next)
	three.Current.Published = false
	return []revisionSource{one, two, three}, revisionFixtureCard(t, d1, "99", "105")
}

func TestRevisionChainCarriesEachVersionOnce(t *testing.T) {
	source, first := revisionFixtureChain(t)
	archived, err := json.Marshal(source)
	if err != nil {
		t.Fatal(err)
	}
	var loaded []revisionSource
	if err := json.Unmarshal(archived, &loaded); err != nil {
		t.Fatal(err)
	}
	rows, days, err := reviseChain(loaded, first, 0)
	if err != nil || len(rows) != 3 || len(days) != len(rows) {
		t.Fatal(len(rows), len(days), err)
	}
	after, err := json.Marshal(loaded)
	if err != nil || string(after) != string(archived) {
		t.Fatal("changed historical source", err)
	}
	for i, row := range rows {
		d, original := days[i], source[i]
		if row.Before != original.Current || row.After.Version != "2" || !row.After.Published ||
			row.After.Revision != "" || row.Day != original.Current.Day ||
			d.PreviousVersion != original.Card.Terms.Version || d.Terms.FillTicks != original.Card.Terms.FillTicks ||
			d.Bill.Through != original.Bill.Through || d.Bill.First != original.Bill.First {
			t.Fatal(i, row, d)
		}
	}
	if rows[0].Delta.Balance != "10.00" || rows[0].Delta.Margin != "2.00" || rows[0].Delta.Available != "8.00" ||
		rows[1].Delta.Opening != "10.00" || rows[1].Delta.ClosePnL != "-10.00" || rows[1].Delta.Balance != "0.00" ||
		days[1].Bill.PriorTicks != 105 || days[1].Terms.FillTicks != 100 {
		t.Fatal(rows)
	}
	want := dailyStatement{
		PreviousLots: "0", Opened: "0", CloseToday: "0", CloseYesterday: "0", ClosingLots: "0",
		Opening: "0.00", HoldingPnL: "0.00", ClosePnL: "0.00", Fee: "0.00", Margin: "0.00",
		Balance: "0.00", Equity: "0.00", Available: "0.00", ExchangeCost: "0.00", CompanyIncome: "0.00",
		Discount: "0.00", Rebate: "0.00",
	}
	if rows[2].Delta != want {
		t.Fatal("flat day delta", rows[2].Delta)
	}

	// Apply just the resulting immutable suffix, then correct the fee on D2.
	// D2's fills are still at 100 although D1's effective mark is now 105.
	source[0].Card = first
	for i := range source {
		source[i].Bill, source[i].Current = days[i].Bill, rows[i].After
		source[i].Current.Revision = "1"
	}
	if _, _, err := reviseChain(source, first, 0); err == nil {
		t.Fatal("same mark and same tariff accepted twice")
	}
	s := revisionFixtureCard(t, "2026-12-25", "100", "104").Snapshot
	s.Rules[4].Rule.Fixed = "5"
	s.Rules[4].Batch = "6"
	second, err := newDailyCard(s, "100", 1, 0, 100000)
	if err != nil {
		t.Fatal(err)
	}
	if err = second.mark("104", "1"); err != nil {
		t.Fatal(err)
	}
	rows, days, err = reviseChain(source[1:], second, 0)
	if err != nil || len(rows) != 2 || rows[0].After.Version != "3" || rows[0].Before.Revision != "1" ||
		rows[0].Delta.Fee != "4.00" || rows[0].Delta.Balance != "-4.00" ||
		rows[1].Delta.Opening != "-4.00" || rows[1].Delta.Balance != "-4.00" ||
		rows[1].After.Statement.Balance != "987.00" || days[0].Terms.Version != second.Terms.Version ||
		days[0].PreviousVersion != source[1].Card.Terms.Version || days[1].Terms != source[2].Card.Terms {
		t.Fatal(rows, days, err)
	}
}

func TestRevisionChainRejectsBrokenHistory(t *testing.T) {
	tests := []struct {
		name string
		edit func([]revisionSource, *dailyCard)
	}{
		{"same mark", func(x []revisionSource, c *dailyCard) { *c = x[0].Card }},
		{"repriced trade", func(x []revisionSource, c *dailyCard) { *c = revisionFixtureCard(t, x[0].Current.Day, "98", "105") }},
		{"wrong tariff", func(x []revisionSource, _ *dailyCard) { x[1].Current.RateVersion = "99" }},
		{"altered underlying rules", func(x []revisionSource, _ *dailyCard) { x[2].Card.Snapshot.Rules[4].Batch = "999" }},
		{"wrong account", func(x []revisionSource, _ *dailyCard) { x[1].Current.Account = "8001002" }},
		{"market", func(x []revisionSource, _ *dailyCard) { x[1].Card.Snapshot.Market = "DCE" }},
		{"version overflow", func(x []revisionSource, _ *dailyCard) { x[2].Current.Version = "9223372036854775807" }},
		{"out of order", func(x []revisionSource, _ *dailyCard) { x[1], x[2] = x[2], x[1] }},
		{"unexpected gap", func(x []revisionSource, _ *dailyCard) { x[1].Next = "2026-12-29" }},
		{"unpublished predecessor", func(x []revisionSource, _ *dailyCard) { x[0].Current.Published = false }},
		{"unmatched statement", func(x []revisionSource, _ *dailyCard) { x[2].Current.Statement.Equity = "0.00" }},
		{"noncontiguous segments", func(x []revisionSource, _ *dailyCard) { x[2].Bill.First++; x[2].Bill.Through++ }},
		{"wire amount mismatch", func(x []revisionSource, _ *dailyCard) { x[1].Bill.Fee++ }},
		{"incorrect opening", func(x []revisionSource, _ *dailyCard) {
			a := x[1].Bill
			a.Opening++
			x[1] = revisionFixtureSource(t, x[1].Card, a, x[1].Next)
		}},
		{"wrong prior mark", func(x []revisionSource, _ *dailyCard) {
			a := x[1].Bill
			a.PriorTicks++
			x[1] = revisionFixtureSource(t, x[1].Card, a, x[1].Next)
		}},
		{"bad carry", func(x []revisionSource, _ *dailyCard) {
			a := x[2].Bill
			a.PriorLots, a.Position = 2, 2
			x[2] = revisionFixtureSource(t, x[2].Card, a, x[2].Next)
		}},
		{"non FIFO", func(x []revisionSource, _ *dailyCard) {
			a := x[1].Bill
			a.CloseYesterday, a.CloseToday = 1, 2
			x[1] = revisionFixtureSource(t, x[1].Card, a, x[1].Next)
		}},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			source, first := revisionFixtureChain(t)
			tc.edit(source, &first)
			if rows, days, err := reviseChain(source, first, 0); err == nil || rows != nil || days != nil {
				t.Fatal("invalid suffix returned partial results", rows, days, err)
			}
		})
	}
	for _, chain := range [][]revisionSource{nil, make([]revisionSource, marketwire.MaxRevisionDays+1)} {
		if _, _, err := reviseChain(chain, dailyCard{}, 0); err == nil {
			t.Fatal("unsupported revision length", len(chain))
		}
	}
}

func TestLongRevisionChain(t *testing.T) {
	start := time.Date(2026, 12, 24, 0, 0, 0, 0, time.UTC)
	date := func(i int) string { return start.AddDate(0, 0, i).Format(time.DateOnly) }
	var source []revisionSource
	a := marketwire.Settlement{First: 12, Through: 12, Segments: 1, Opening: 100000, Opened: 2, Lots: 2, Position: 2}
	for i := 0; i < 514; i++ {
		row := revisionFixtureSource(t, revisionFixtureCard(t, date(i), "100", "100"), a, date(i+1))
		source = append(source, row)
		a = marketwire.Settlement{First: a.Through + 1, Through: a.Through + 2, Segments: 2, Opening: row.Bill.Balance, PriorLots: 2, PriorTicks: 100, Position: 2}
	}
	first := revisionFixtureCard(t, date(0), "100", "105")
	rows, days, err := reviseChain(source, first, 0)
	if err != nil || len(days) != len(source) || len(rows) != len(source) || days[1].Bill.PriorTicks != 105 || days[513].Bill.Balance != source[513].Bill.Balance {
		t.Fatal(len(rows), len(days), err)
	}
	source[512].Next = date(514)
	if _, _, err := reviseChain(source, first, 0); err == nil {
		t.Fatal("gap accepted")
	}
}
