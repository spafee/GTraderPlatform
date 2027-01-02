package main

import (
	"maps"
	"testing"
	"time"
)

func TestTraderValuation(t *testing.T) {
	at := "2026-12-25T02:00:00Z"
	clock, _ := time.Parse(time.RFC3339, at)
	q := familyOrder{mandateProbe: mandateProbe{Account: "A", Contract: "X"}, Price: "4000", Top: &simTop{Exchange: at, Bid: 19995, Ask: 20005, Sequence: 1}}
	q.At = at
	r := familyDecision{Counter: "CN", CounterVersion: 1, ticks: 20000}
	r.Quote.Multiplier = 300
	b := traderBook{}
	b.rememberQuote(q, r, false)
	p := fundPicture{quotes: maps.Clone(b.quotes), clock: clock, digits: 2}
	pos := positionPicture{Contract: "X", Counter: "CN", Version: "1", Multiplier: "300", Lots: 2, Notional: "2400000.00", Average: "unused", Side: "short"}
	rows := []positionPicture{pos}
	if n, ok := p.floating("A", rows); !ok || n != -60000 || rows[0].MarkPrice != "4001.000000000" || rows[0].MarkSource != "策略" {
		t.Fatal(n, ok, rows)
	}
	bad := func(id string, row positionPicture) {
		t.Helper()
		if _, ok := p.floating(id, []positionPicture{row}); ok {
			t.Fatal(id, row)
		}
	}
	bad("B", pos)
	other := pos
	other.Version = "2"
	bad("A", other)
	if _, ok := p.floating("A", []positionPicture{pos, other}); ok {
		t.Fatal("partial aggregation")
	}
	p.clock = clock.Add(time.Second + 1)
	bad("A", pos)
	p.clock = clock.Add(time.Second)
	b.rememberQuote(q, r, true)
	if len(b.quotes) != 0 {
		t.Fatal("late execution kept quote")
	}
	if n, ok := p.floating("A", []positionPicture{pos}); !ok || n != -60000 {
		t.Fatal("published snapshot changed")
	}
}
