package main

import (
	"math"
	"testing"

	"gtrader/manager/internal/marketwire"
)

// One tick is 1 CNY per contract in these tests. Separate closing fees
// distinguish a rebased yesterday lot from a same-day round trip.
func revisionFixtureCard(t *testing.T, day, fill, mark string) dailyCard {
	t.Helper()
	rule := func(kind, percent, fixed, action, holding string) rateRule {
		r := sampleRate(kind, "exchange", "SHFE", percent)
		r.Start, r.Fixed, r.Action, r.Holding = "2026-12-01", fixed, action, holding
		return r
	}
	s := rateSnapshot{Account: "8001001", Contract: "AG2703", Day: day,
		rateContract: rateContract{"SHFE", "AG", "CNY", 1}, Digits: 2, Rounding: "half_up",
		Rules: []rateCandidate{
			{"1", rule("margin", "10", "0", "any", "any")},
			{"2", rule("margin", "20", "0", "any", "night")},
			{"3", rule("fee", "0", "1", "open", "day")},
			{"4", rule("fee", "0", "2", "closeToday", "day")},
			{"5", rule("fee", "0", "3", "closeYesterday", "night")},
		}}
	c, err := newDailyCard(s, fill, 1, 0, 100000)
	if err != nil {
		t.Fatal(err)
	}
	if err := c.mark(mark, "1"); err != nil {
		t.Fatal(err)
	}
	return c
}

func TestRevisionCorrectedMarkDoesNotRepriceHistory(t *testing.T) {
	c := revisionFixtureCard(t, "2026-12-24", "99", "105")
	// The old closing mark was 100. Replace it with 105 on two lots,
	// without changing the actual executions or replaying old cash deltas.
	original := marketwire.Settlement{First: 12, Through: 12, Segments: 1,
		Opened: 2, Lots: 2, Position: 2, MarkTicks: 100, Opening: 100000,
		Fee: 200, MarkPnL: 200, Balance: 100000, Margin: 4000, Available: 96000}
	day1, st1, err := calculateRevision(c, original, original.Opening, 0)
	if err != nil || st1.HoldingPnL != "12.00" || st1.Fee != "2.00" || st1.Balance != "1010.00" ||
		st1.Margin != "42.00" || st1.Available != "968.00" || day1.MarkTicks != 105 || day1.First != 12 {
		t.Fatal(day1, st1, err)
	}

	// Today's actual fill stayed at 100. Sell both carried lots there,
	// then open two and close one today. The +10 from correcting yesterday
	// reverses as -10 realized today, not as a second increase to equity.
	c2 := revisionFixtureCard(t, "2026-12-25", "100", "104")
	facts := marketwire.Settlement{First: 13, Through: 14, Segments: 2,
		PriorTicks: 100, PriorLots: 2, CloseYesterday: 2, Opened: 2, CloseToday: 1, Lots: 5, Position: 1}
	day2, st2, err := calculateRevision(c2, facts, day1.Balance, day1.MarkTicks)
	if err != nil || st2.Opening != st1.Balance || st2.ClosePnL != "-10.00" ||
		st2.HoldingPnL != "4.00" || st2.Fee != "10.00" || st2.Balance != "994.00" ||
		st2.Margin != "20.80" || st2.Available != "973.20" || day2.PriorTicks != 105 ||
		day2.First != 13 || day2.Through != 14 || day2.Segments != 2 {
		t.Fatal(day2, st2, err)
	}
	old, _, err := calculateRevision(c2, facts, original.Balance, original.MarkTicks)
	if err != nil || old.Balance != day2.Balance || old.ClosePnL != 0 {
		t.Fatal(old, err)
	}
	if recomputed, err := reconcileDaily(c2, day2); err != nil || recomputed != st2 {
		t.Fatal(recomputed, err)
	}

	// No new fills. The surviving lot must still settle from day2's mark.
	c3 := revisionFixtureCard(t, "2026-12-28", "104", "101")
	last, st3, err := calculateRevision(c3, marketwire.Settlement{PriorLots: 1, Position: 1}, day2.Balance, day2.MarkTicks)
	if err != nil || st3.Fee != "0.00" || st3.HoldingPnL != "-3.00" || st3.Balance != "991.00" || st3.Margin != "20.20" {
		t.Fatal(last, st3, err)
	}
}

func TestRevisionRoundingAndDiscount(t *testing.T) {
	s := revisionFixtureCard(t, "2026-12-24", "99", "100").Snapshot
	s.Rules[1].Rule.Percent = "0.005" // 0.005 CNY per lot before rounding
	company := sampleRate("fee", "account", s.Account, "0")
	company.Start, company.Fixed, company.Discount, company.Rebate = "2026-12-24", "3", "10", "20"
	s.Rules = append(s.Rules, rateCandidate{"6", company})
	c, err := newDailyCard(s, "99", 1, 0, 100000)
	if err != nil {
		t.Fatal(err)
	}
	if err = c.mark("100", "2"); err != nil {
		t.Fatal(err)
	}
	facts := marketwire.Settlement{Opened: 3, Lots: 3, Position: 3}
	row, bill, err := calculateRevision(c, facts, 100000, 0)
	if err != nil || bill.Fee != "9.48" || bill.ExchangeCost != "3.00" || bill.CompanyIncome != "6.48" ||
		bill.Discount != "0.90" || bill.Rebate != "1.62" || bill.Margin != "0.02" ||
		bill.Available != "993.50" || row.Available != 99350 {
		t.Fatal(row, bill, err)
	}
}

func TestRevisionInvalidBasisAndSignedBounds(t *testing.T) {
	base := revisionFixtureCard(t, "2026-12-25", "100", "101")
	facts := marketwire.Settlement{PriorLots: 1, CloseYesterday: 1, Opened: 2, Lots: 3, Position: 2}
	cases := []struct {
		name string
		edit func(*dailyCard, *marketwire.Settlement, *int64, *int64)
	}{
		{"negative volume", func(_ *dailyCard, a *marketwire.Settlement, _, _ *int64) { a.Lots = -1 }},
		{"oversized batch", func(_ *dailyCard, a *marketwire.Settlement, _, _ *int64) {
			a.Lots, a.Opened, a.Position = 3073, 3072, 3072
		}},
		{"position", func(_ *dailyCard, a *marketwire.Settlement, _, _ *int64) { a.Position++ }},
		{"no prior mark", func(_ *dailyCard, _ *marketwire.Settlement, _, prior *int64) { *prior = 0 }},
		{"missing fee", func(c *dailyCard, _ *marketwire.Settlement, _, _ *int64) { c.Snapshot.Rules = c.Snapshot.Rules[:4] }},
		{"stale fee", func(c *dailyCard, _ *marketwire.Settlement, _, _ *int64) { c.Terms.CloseYesterday = "0" }},
		{"wrong margin", func(c *dailyCard, _ *marketwire.Settlement, _, _ *int64) { c.Terms.Numerator++ }},
		{"wrong fill", func(c *dailyCard, _ *marketwire.Settlement, _, _ *int64) { c.View.FillPrice = "99" }},
		{"overflow pnl", func(_ *dailyCard, _ *marketwire.Settlement, _, prior *int64) { *prior = math.MaxInt64 }},
		{"overflow before fee", func(_ *dailyCard, _ *marketwire.Settlement, cash, _ *int64) { *cash = math.MaxInt64 }},
		{"overflow available", func(_ *dailyCard, _ *marketwire.Settlement, cash, _ *int64) { *cash = math.MinInt64 + 1000 }},
	}
	for _, test := range cases {
		t.Run(test.name, func(t *testing.T) {
			c, a := base, facts
			opening, prior := int64(100000), int64(100)
			test.edit(&c, &a, &opening, &prior)
			row, bill, err := calculateRevision(c, a, opening, prior)
			if err == nil || row != (marketwire.Settlement{}) || bill != (dailyStatement{}) {
				t.Fatal("invalid revision returned a usable result", row, bill, err)
			}
		})
	}
	_, bill, err := calculateRevision(base, facts, -100, 100)
	if err != nil || bill.Balance != "-4.00" || bill.Available != "-44.40" {
		t.Fatal("negative equity must remain visible", bill, err)
	}
}
