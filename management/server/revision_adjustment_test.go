package main

import (
	"strconv"
	"strings"
	"testing"

	"gtrader/manager/internal/marketwire"
)

func TestRevisionPositionSuffix(t *testing.T) {
	source, _ := revisionFixtureChain(t)
	if _, _, err := reviseChain(source, source[0].Card, -1); err == nil || !strings.Contains(err.Error(), "平昨") {
		t.Fatal("accepted a reduction that reclassifies a close", err)
	}
	// Book three more lots at 100 *after* the first day's marking, carry
	// them to 104 and then 101. Original offsets and fees are untouched.
	rows, days, err := reviseChain(source, source[0].Card, 3)
	if err != nil {
		t.Fatal(err)
	}
	if rows[0].Delta.Balance != "0.00" || rows[0].Delta.Margin != "60.00" || rows[0].Delta.ClosingLots != "3" ||
		rows[1].Delta.HoldingPnL != "12.00" || rows[2].Delta.HoldingPnL != "-9.00" ||
		rows[2].Delta.Balance != "3.00" || rows[2].Delta.Margin != "60.60" || rows[2].Delta.Available != "-57.60" {
		t.Fatal(rows)
	}
	for i, row := range rows {
		facts, bill := source[i].Bill, days[i].Bill
		if bill.Position != facts.Position+3 || facts.Opened != bill.Opened || facts.CloseYesterday != bill.CloseYesterday ||
			facts.CloseToday != bill.CloseToday || facts.Lots != bill.Lots || facts.Fee != bill.Fee ||
			i > 0 && (bill.Adjustment != 0 || days[i].Delta != 0 || row.Delta.PreviousLots != "3") {
			t.Fatal(i, row, bill)
		}
		source[i].Current = row.After
		source[i].Bill = bill
		source[i].PriorRevised = i > 0
	}
	if !strings.Contains(marketwire.EncodeChain(days), "|adjustment=3@3;") {
		t.Fatal("unsigned change")
	}
	// A later correction on day 2 must survive one more replay from day 1.
	rows, days, err = reviseChain(source[1:], source[1].Card, -2)
	if err != nil {
		t.Fatal(err)
	}
	if rows[0].After.Adjustment != "-2" || rows[0].Delta.HoldingPnL != "0.00" || rows[1].Delta.HoldingPnL != "6.00" {
		t.Fatal(rows)
	}
	for i := range rows {
		source[i+1].Current = rows[i].After
		source[i+1].Bill = days[i].Bill
	}
	if _, _, err = reviseChain(source, source[0].Card, -3); err == nil {
		t.Fatal("missed later negative position")
	}
	rows, days, err = reviseChain(source, source[0].Card, -1)
	if err != nil || rows[0].After.Adjustment != "2" || rows[1].After.Adjustment != "-2" ||
		days[1].Bill.Position != 1 || days[2].Bill.Position != 1 || days[2].Bill.Balance != 99900 {
		t.Fatal(days, err)
	}
}

func TestRevisionAdjustmentWire(t *testing.T) {
	src, _ := revisionFixtureChain(t)
	for _, delta := range []int64{1, -1, -2} {
		_, days, err := reviseChain(src[:1], src[0].Card, delta)
		if err != nil {
			t.Fatal(err)
		}
		d := days[0]
		token := strconv.FormatInt(delta, 10)
		if !strings.HasSuffix(marketwire.EncodeChain(days), "|adjustment="+token+"@"+token) {
			t.Fatal("missing signed adjustment")
		}
		r := marketwire.Receipt{Key: marketwire.Key{Current: d.Terms}, Generation: "12", Evidence: d.Bill.Evidence()}
		if got, ok := r.Settlement(); !ok || got != d.Bill {
			t.Fatal(got, ok)
		}
		base, _, _ := strings.Cut(r.Evidence, "|adjustment=")
		for _, bad := range []string{"", "|adjustment=0", "|adjustment=+1", "|adjustment=-01", "|adjustment=1|adjustment=1", "|adjustment=2000000000"} {
			r.Evidence = base + bad
			if _, ok := r.Settlement(); ok {
				t.Fatalf("accepted invalid evidence %s", bad)
			}
		}
	}
	for _, delta := range []int64{marketwire.MaxPosition + 1, marketwire.MaxPosition, -3, -marketwire.MaxPosition - 1} {
		if _, _, err := reviseChain(src[:1], src[0].Card, delta); err == nil {
			t.Fatal("accepted invalid closing", delta)
		}
	}
}

func TestRevisionLegacyAndAdjustedEvidence(t *testing.T) {
	source, first := revisionFixtureChain(t)
	prior := source[0].Bill
	r := marketwire.Receipt{Key: marketwire.Key{Current: source[0].Card.Terms}, Generation: "12", Evidence: prior.Evidence()}
	if strings.Contains(r.Evidence, "|adjustment=") {
		t.Fatal("legacy evidence changed")
	}
	for i := range source {
		source[i].Current.Adjustment = "" // Missing on older saved plans.
	}
	_, days, err := reviseChain(source, first, 0)
	if err != nil || strings.Contains(marketwire.EncodeChain(days), "|adjustment=") {
		t.Fatal("legacy price-only request changed", err)
	}
	_, adjusted, err := reviseChain(source, first, 1)
	if err != nil {
		t.Fatal(err)
	}
	if err = verifyRevisionFills(r, adjusted[0].Bill); err != nil {
		t.Fatal(err)
	}
	forged := adjusted[0].Bill
	forged.Opened++
	forged.Lots++
	forged.Position++
	if err = verifyRevisionFills(r, forged); err == nil {
		t.Fatal("allowing a change to original volume")
	}
	same := append([]marketwire.RevisionDay(nil), adjusted...)
	same[0].Delta = 0
	if marketwire.ChainID(same) == marketwire.ChainID(adjusted) {
		t.Fatal("signed inventory intent lost")
	}
}
