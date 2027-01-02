package main

import (
	"math"
	"os"
	"slices"
	"strconv"
	"testing"
)

// Use the existing two-process, PostgreSQL-backed scenario. A partial
// opening fill and a pending cancellation must survive both publications,
// loss of the private child and a verified journal replay.
func verifyDeskMarks(t *testing.T, d *traderDesk, o *bookOrder) {
	t.Helper()
	b := o.book
	q := deskSettlement{Epoch: d.epoch, Master: b.master, Currency: o.decision.Quote.Currency, Market: o.decision.Quote.Market, Day: tradeDay, Calendar: 2, CalendarVersion: 1, OwnerCut: b.ownerVersion}
	reject := func(x deskSettlement) {
		t.Helper()
		n, v, m := len(d.journal.Events), b.ownerVersion, b.check.family
		if _, err := d.postSettlement(x); err == nil || b.frozen || n != len(d.journal.Events) || v != b.ownerVersion || m != b.check.family {
			t.Fatal("invalid command altered the owner")
		}
	}
	wrong := q
	wrong.OwnerCut++
	reject(wrong)
	prior := b.check.family
	count := len(d.journal.Events)
	digest, err := d.postSettlement(q)
	if err != nil || digest == "" || b.ownerVersion != q.OwnerCut {
		t.Fatal("cut", err)
	}
	cutPicture := d.published.Load()
	verifyPicture := func(pic *deskPicture, want string) {
		t.Helper()
		got := pic.funds[0].settlements
		if len(got) != 1 || got[0].Market != q.Market || got[0].Day != q.Day || got[0].Revision != want || got[0].OwnerCut != strconv.FormatUint(q.OwnerCut, 10) || got[0].CalendarVersion != strconv.FormatUint(q.CalendarVersion, 10) {
			t.Fatal("incorrect settlement snapshot", got, want)
		}
	}
	verifyPicture(cutPicture, "0")
	original := b.closings[q.Market].parcels
	if len(original) != 2 || original[0].lots != 1 || original[0] != original[1] || original[0].margin != 12000000 {
		t.Fatal("unexpected inventory", original)
	}
	lot := original[0]
	m := deskMark{lot.value + 10, lot.margin + 2, lot.gain(lot.value + 10)}
	first := q
	first.Source, first.CutDigest, first.Revision, first.Marks = "approved-1", digest, 1, []deskMark{m, m}
	wrong = first
	wrong.Marks = slices.Clone(first.Marks)
	wrong.Marks[0].PnL++
	reject(wrong)
	wrong = first
	wrong.CutDigest = "wrong"
	reject(wrong)
	wrong = first
	wrong.Revision = 2
	reject(wrong)
	b.quotes = map[quoteKey]deskQuote{{contract: "IF2701"}: {market: q.Market}, {contract: "foreign"}: {market: "other"}}
	receipt, err := d.postSettlement(first)
	if len(b.quotes) != 1 || b.quotes[quoteKey{contract: "foreign"}].market != "other" {
		t.Fatal("wrong settlement quote invalidation")
	}
	if err != nil || receipt == "" || b.check.family != prior+2*m.PnL-4 || !o.pending || o.decision.Working != 5 {
		t.Fatal("initial publication", err, b.check.family, prior)
	}
	firstPicture := d.published.Load()
	verifyPicture(firstPicture, "1")
	picture := firstPicture.funds[0].row(o.order.Account)
	if picture["warning"] != nil || picture["positionWarning"] != nil || picture["marked"] != minorDisplay(2*m.PnL, b.digits) {
		t.Fatal(picture)
	}
	if again, err := d.postSettlement(first); err != nil || again != receipt {
		t.Fatal("non-idempotent publication")
	}
	if again, err := d.postSettlement(q); err != nil || again != digest {
		t.Fatal("non-idempotent cutoff")
	}
	wrong = first
	wrong.Source = "different-approval"
	reject(wrong)
	correction := first
	correction.Revision, correction.Source = 2, "approved-2"
	correction.Marks = []deskMark{{lot.value, lot.margin, 0}, {lot.value, lot.margin, 0}}
	if _, err := d.postSettlement(correction); err != nil || b.check.family != prior || b.ownerVersion != q.OwnerCut+2 || len(d.journal.Events) != count+3 {
		t.Fatal("correction", err)
	}
	reject(first)
	verifyPicture(cutPicture, "0")
	verifyPicture(firstPicture, "1")
	verifyPicture(d.published.Load(), "2")
}

func TestTraderSettlementTail(t *testing.T) {
	if os.Getenv("MANAGER_MARKET_SOURCE") == "" {
		t.Skip("requires private manager_market_source")
	}
	if _, ok := markCash(math.MaxInt64, -1, -1); ok {
		t.Fatal("masked intermediate overflow")
	}
	d := newTraderDesk(accounts{})
	d.journal = &deskJournal{Version: 9, Day: tradeDay, Epoch: d.epoch}
	b := &traderBook{retainProof: true, master: "001", opening: bookBases{"002": {version: 1, cash: 1000}}, scopes: map[[2]string]bool{{"002", "IF2701"}: true}, ids: map[string]int{}, check: newFamilyCheck()}
	d.books[[2]string{"001", "CNY"}] = b
	defer b.freeze()
	order := func(n, filled int, close bool) {
		t.Helper()
		q := familyOrder{mandateProbe: mandateProbe{Account: "002", Contract: "IF2701", Purpose: "speculation", Direction: "buy", Offset: "open"}, Trader: "T01", Price: "100", Lots: n, Filled: filled, Batch: 1}
		r := familyDecision{Account: "002", Master: "001", Grant: "1", Counter: "C1", CounterVersion: 1, Revision: 1, FundVersion: 1, available: 1000, total: 1500, margin: 100 * int64(n), filledMargin: 100 * int64(filled), ticks: 100}
		r.Quote.Multiplier, r.Quote.Market, r.Quote.Currency = 1, "CFFEX", "CNY"
		if close {
			q.Direction, q.Offset, q.Price = "sell", "closeToday", "115"
			r.margin, r.filledMargin, r.ticks = 0, 0, 115
		}
		rows := []familyDecision{r}
		b.used++
		if err := b.apply([]familyOrder{q}, rows); err != nil || rows[0].Token == "" {
			t.Fatal("order", err, rows[0].Reason)
		}
		d.orders = append(d.orders, &bookOrder{book: b, order: q, decision: rows[0]})
	}
	order(3, 3, false)
	q := deskSettlement{Epoch: d.epoch, Master: "001", Currency: "CNY", Market: "CFFEX", Day: tradeDay, Calendar: 2, CalendarVersion: 1, OwnerCut: b.ownerVersion}
	digest, err := d.postSettlement(q)
	if err != nil {
		t.Fatal("cut", err)
	}
	order(2, 1, true)
	order(2, 2, false)
	q.CutDigest, q.Source, q.Revision, q.Marks = digest, "approved-A", 1, []deskMark{{110, 80, 30}}
	if _, err = d.postSettlement(q); err != nil {
		t.Fatal(err)
	}
	// One closed lot realizes 15. Two survivors gain 20 and require 160;
	// the two new lots require 200. One of the survivors remains locked.
	expect := func(cash, marked, margin string) {
		t.Helper()
		row := d.published.Load().funds[0].row("002")
		positions, ok := row["positions"].([]positionPicture)
		if !ok || len(positions) != 1 || positions[0].Locked != 1 || positions[0].Lots != 4 || row["remaining"] != cash || row["marked"] != marked || row["margin"] != margin || row["realized"] != "15" {
			t.Fatal(row)
		}
	}
	expect("675", "20", "360")
	q.Marks[0] = deskMark{105, 90, 15}
	if d.journal.Events[1].Settlement.Marks[0].Value != 110 {
		t.Fatal("mutable receipt")
	}
	q.Source, q.Revision = "approved-B", 2
	if _, err = d.postSettlement(q); err != nil {
		t.Fatal(err)
	}
	expect("645", "10", "380")
	// A full legacy journal may return its matching latest receipts, but
	// must refuse a new revision before changing either side of the book.
	latest := b.closings[q.Market].applied
	d.journal.Events = make([]deskEvent, 12288)
	if got, err := d.postSettlement(q); err != nil || got != latest {
		t.Fatal("full journal lost latest mark", err)
	}
	cutoff := b.closings[q.Market].boundary
	if got, err := d.postSettlement(cutoff); err != nil || got != digest {
		t.Fatal("full journal lost cutoff", err)
	}
	q.Source, q.Revision = "approved-C", 3
	if _, err = d.postSettlement(q); err == nil || b.frozen || len(d.journal.Events) != 12288 {
		t.Fatal("full journal accepted new mark")
	}
	expect("645", "10", "380")
}

// A correction must not occupy the last slots for orders or confirmations.
// Fill the accounting boundary without issuing thousands of synthetic orders.
func TestDeskJournalReserve(t *testing.T) {
	d := newTraderDesk(accounts{})
	b := &traderBook{used: 2, partials: 1}
	d.books[[2]string{"M", "CNY"}] = b
	d.orders = []*bookOrder{{book: b, pending: true, decision: familyDecision{Working: 1}}, {book: b, decision: familyDecision{Working: 2}}}
	d.recorded = 3
	// Three admission rows, two core orders, one partial and one pending cancel.
	// Capacity left for 4093 admissions, 2046 more orders, 2047 more partials,
	// and three reports on existing orders.
	const boundary = 12288 - (4093 + 2*2046 + 2047 + 3)
	d.journal = &deskJournal{Version: 9, Events: make([]deskEvent, boundary)}
	if d.settlementRoom() {
		t.Fatal("spent the trading reserve")
	}
	d.journal.Events = d.journal.Events[:boundary-1]
	if !d.settlementRoom() {
		t.Fatal("last available event refused")
	}
	d.journal.Events = d.journal.Events[:boundary]
	d.orders[1].decision.Working = 0
	if !d.settlementRoom() {
		t.Fatal("completed orders still consume future reports")
	}
}

func TestLegacyDeskReportReserve(t *testing.T) {
	o := &bookOrder{order: familyOrder{Lots: 5}, decision: familyDecision{Working: 4, Executed: 1}}
	d := newTraderDesk(accounts{})
	d.orders = []*bookOrder{o}
	events := make([]deskEvent, 12288)
	d.journal = &deskJournal{Version: 9, Events: events[:12288-5]}
	if !d.hasReportRoom(1) || d.hasReportRoom(2) {
		t.Fatal("batch did not reserve two reports per new order")
	}
	d.journal.Events = events[:12288-2]
	if d.hasReportRoom(1) || d.reportRoom(o, "fill", 2) || !d.reportRoom(o, "fill", 1) || !d.reportRoom(o, "cancel", 0) || !d.reportRoom(o, "fill", 5) {
		t.Fatal("remaining slots must cover cancellation and final report")
	}
	o.pending = true
	d.journal.Events = events[:12288-1]
	if d.reportRoom(o, "fill", 3) || !d.reportRoom(o, "confirm", 1) {
		t.Fatal("pending cancel lost final report")
	}
	o.pending, o.confirmed, o.decision.Working = false, true, 0
	d.journal.Events = events
	if !d.reportRoom(o, "cancel", 0) || !d.reportRoom(o, "confirm", 1) || d.reportRoom(o, "confirm", 2) || d.hasReportRoom(0) {
		t.Fatal("full journal must only return existing receipts")
	}
}
