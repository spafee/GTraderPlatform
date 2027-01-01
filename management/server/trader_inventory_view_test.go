package main

import "testing"

func TestTraderInventoryView(t *testing.T) {
	key := inventoryKey{"0001", "IF2701", "CN01", "speculation", 9007199254740993, 300, false}
	short, other, hedge := key, key, key
	short.short = true
	other.account = "0002"
	hedge.purpose = "hedge"
	b := &traderBook{digits: 2, master: "M", check: newFamilyCheck(), opening: bookBases{"0001": {cash: 1200000}}}
	b.check.inventory = dayInventory{
		{"CFFEX", 0, key, "9", 1, 120000000, 50, true}, {"CFFEX", 0, key, "", 2, 120030000, 101, false}, {"CFFEX", 0, short, "", 3, 120000000, 99, true},
		{"CFFEX", 0, hedge, "", 1, 121000000, 51, false}, {"CFFEX", 0, other, "", 1337, 1, 1234, false}}
	b.check.remaining["0001"] = 1199699
	d := &traderDesk{books: map[[2]string]*traderBook{{"M", "CNY"}: b}}
	add := func(k inventoryKey, offset, direction, token string, n, w int, m int64) {
		o := &bookOrder{book: b, order: familyOrder{mandateProbe: mandateProbe{Account: k.account, Contract: k.contract, Purpose: k.purpose, Direction: direction, Offset: offset}}, decision: familyDecision{Account: k.account, Counter: k.counter, CounterVersion: k.version, Executed: n, Working: w, Token: token, margin: m, filledMargin: m}}
		o.decision.Quote.Multiplier = k.multiplier
		d.orders = append(d.orders, o)
	}
	add(key, "open", "buy", "1", 3, 0, 151)
	add(short, "open", "sell", "2", 3, 0, 99)
	add(hedge, "open", "buy", "3", 1, 0, 51)
	add(key, "closeToday", "sell", "9", 0, 1, 0)
	d.publishFunds()
	snap := d.published.Load().funds[0]
	d.orders[3].decision.Working = 0
	b.check.inventory[0].token = ""
	rows, ok := snap.positions("0001", 301)
	if !ok || len(rows) != 3 || rows[1].Version != "9007199254740993" || rows[1].Lots != 3 || rows[1].OvernightLots != 1 || rows[2].OvernightLots != 3 || rows[1].Locked != 1 || rows[1].Free != 2 || rows[1].Average != "4000.66666667" || rows[1].Notional != "3600600.00" || rows[1].Margin != "1.51" || rows[2].Side != "short" {
		t.Fatal(rows, ok)
	}
	if _, ok := snap.positions("0001", 302); ok {
		t.Fatal("accepted unmatched margin")
	}
	snap.inventory[0].token = "8"
	if row := snap.row("0001"); row["positions"] != nil || row["positionWarning"] == nil {
		t.Fatal(row)
	}
	snap.inventory[0].token = "9"
	snap.facts[0].executed--
	snap.facts[1].executed--
	if _, ok := snap.positions("0001", 301); ok {
		t.Fatal("net hid gross mismatch")
	}
	snap.frozen = true
	if row := snap.row("0001"); row["positions"] != nil || row["warning"] == nil {
		t.Fatal(row)
	}
}

func TestTraderQuantityView(t *testing.T) {
	key := [2]string{"A", "IF"}
	b := &traderBook{check: newFamilyCheck()}
	b.check.usage[key] = quantityUsage{6, 9}
	b.check.usage[[2]string{"B", "IF"}] = quantityUsage{30, 40}
	d := &traderDesk{books: map[[2]string]*traderBook{{"X", "CNY"}: b}}
	for _, v := range [][2]int{{4, 1}, {3, 1}} {
		d.orders = append(d.orders, &bookOrder{book: b, order: familyOrder{mandateProbe: mandateProbe{Account: "A", Contract: "IF", Offset: "open"}}, decision: familyDecision{Executed: v[0], Working: v[1]}})
	}
	d.publishFunds()
	delete(b.check.usage, key)
	p := d.published.Load().funds[0]
	pos := []positionPicture{{Contract: "IF", Lots: 1}, {Contract: "IF", Lots: 3}}
	rows, ok := p.quantities("A", pos)
	if !ok || len(rows) != 1 || rows[0].Opened != 7 || rows[0].Working != 2 || rows[0].Position != 4 {
		t.Fatal(rows)
	}
	g := &mandateEntry{Revision: 1, Receipt: "ok"}
	g.Policy.quantityLimits = quantityLimits{GrossLots: "5", DayLots: "11"}
	if compareLimits(rows, g, grantVersions{2, 2}) || !compareLimits(rows, g, grantVersions{1, 1}) || rows[0].GrossLeft != "0" || rows[0].DayLeft != "2" {
		t.Fatal(rows)
	}
	p.quantitiesByKey[key] = quantityUsage{6, 8}
	if _, ok = p.quantities("A", pos); ok {
		t.Fatal("day mismatch")
	}
	delete(p.quantitiesByKey, key)
	if _, ok = p.quantities("A", pos); ok {
		t.Fatal("missing usage")
	}
}
