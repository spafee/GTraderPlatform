package main

import (
	"os"
	"testing"
)

func TestTraderBookStopsOnOwnerLoss(t *testing.T) {
	if os.Getenv("MANAGER_MARKET_SOURCE") == "" {
		t.Skip("requires private manager_market_source")
	}
	b := &traderBook{master: "001", ids: map[string]int{}, check: newFamilyCheck(), used: 1}
	defer b.freeze()
	orders := []familyOrder{{mandateProbe: mandateProbe{Account: "002", Contract: "IF2701"}, Trader: "T01", Lots: 1, Batch: 1}}
	row := familyDecision{Master: "001", Account: "002", Grant: "1", Counter: "C1", CounterVersion: 1, Revision: 1, FundVersion: 1, available: 100, total: 100, margin: 10, ticks: 1}
	row.Quote.Market = "CFFEX"
	if err := b.apply(orders, []familyDecision{row}); err != nil {
		t.Fatal(err)
	}
	original := b.process
	if err := original.Kill(); err != nil {
		t.Fatal(err)
	}
	b.used++
	if err := b.apply(orders, []familyDecision{row}); err == nil {
		t.Fatal("lost owner recreated")
	}
	b.freeze()
	if b.process != original || b.check.remaining["002"] != 90 || b.apply(orders, []familyDecision{row}) == nil {
		t.Fatal("silent unfreeze")
	}
}
