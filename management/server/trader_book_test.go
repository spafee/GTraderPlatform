package main

import (
	"os"
	"testing"
)

func TestTraderBookStopsOnOwnerLoss(t *testing.T) {
	if os.Getenv("MANAGER_MARKET_SOURCE") == "" {
		t.Skip("requires private manager_market_source")
	}
	b := &traderBook{retainProof: true, master: "001", ids: map[string]int{}, check: newFamilyCheck(), used: 1}
	defer b.freeze()
	orders := []familyOrder{{mandateProbe: mandateProbe{Account: "002", Contract: "IF2701", Purpose: "speculation"}, Trader: "T01", Price: "1", Lots: 1, Batch: 1}}
	row := familyDecision{Master: "001", Account: "002", Grant: "1", Counter: "C1", CounterVersion: 1, Revision: 1, FundVersion: 1, available: 100, total: 100, margin: 10, ticks: 1}
	row.Quote.Multiplier = 1
	row.Quote.Market = "CFFEX"
	if err := b.apply(orders, []familyDecision{row}); err != nil {
		t.Fatal(err)
	}
	if b.lastImage == "" {
		t.Fatal("no retained receipt")
	}
	original := b.process
	if err := original.Kill(); err != nil {
		t.Fatal(err)
	}
	b.used++
	if err := b.apply(orders, []familyDecision{row}); err == nil {
		t.Fatal("lost owner recreated")
	}
	if b.lastImage != "" {
		t.Fatal("previous proof survived uncertain write")
	}
	b.freeze()
	if b.process != original || b.check.remaining["002"] != 90 || b.apply(orders, []familyDecision{row}) == nil {
		t.Fatal("silent unfreeze")
	}
}

func TestTraderFundsSnapshot(t *testing.T) {
	done := make(chan struct{})
	b := &traderBook{master: "M", digits: 2, opening: bookBases{"A": {cash: 100}, "B": {}}, check: newFamilyCheck(), done: done}
	b.check.remaining["A"] = 30
	b.check.family = 30
	o := &bookOrder{book: b, decision: familyDecision{Account: "A", margin: 64, fee: 6, filledMargin: 32, filledFee: 3, Working: 1}}
	d := &traderDesk{books: map[[2]string]*traderBook{{"M", "CNY"}: b}, orders: []*bookOrder{o}}
	d.publishFunds()
	p := d.published.Load().funds[0]
	b.opening["A"] = bookBase{}
	b.check.remaining["A"] = 0
	o.decision.Working = 0
	if r := p.row("A"); r["held"] != "0.35" || r["remaining"] != "0.30" || r["margin"] != "0.32" || r["fee"] != "0.03" {
		t.Fatal(r)
	}
	if r := p.row("B"); r["remaining"] != nil || r["warning"] == nil {
		t.Fatal(r)
	}
	close(done)
	if r := p.row("A"); r["remaining"] != nil || r["family"] != nil || r["warning"] == nil {
		t.Fatal(r)
	}
}

func TestTraderPurposeCode(t *testing.T) {
	for purpose, want := range map[string]int{"speculation": 0, "hedge": 1, "arbitrage": 2, "": 3, "other": 3} {
		q := familyOrder{mandateProbe: mandateProbe{Purpose: purpose}}
		if q.purposeCode() != want {
			t.Fatal(purpose, q.purposeCode())
		}
	}
}
