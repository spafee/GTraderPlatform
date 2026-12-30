package main

import (
	"encoding/json"
	"github.com/jackc/pgx/v5"
	"strings"
	"testing"
)

func TestTradeProjectionInitialization(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	for range 2 {
		if _, err := db.Exec(ctx, tradeSchema); err != nil {
			t.Fatal(err)
		}
	}
	var n, q, c, pending, mismatch int
	err := db.QueryRow(ctx, `SELECT (SELECT count(*) FROM manager_trade_orders),
        (SELECT sum(quantity) FROM manager_trade_fills WHERE account_id='8001001' AND day='2026-12-25'),
        (SELECT sum(quantity) FROM manager_trade_positions WHERE account_id='8001001' AND day='2026-12-25'),
        (SELECT count(*) FROM manager_trade_events WHERE event='pending'),
        (SELECT count(*) FROM manager_trade_reconciliation WHERE status<>'matched')`).Scan(&n, &q, &c, &pending, &mismatch)
	if err != nil || n != 48 || q != 6 || c != 6 || pending != 1 || mismatch != 3 {
		t.Fatalf("unexpected projection: orders=%d fills=%d positions=%d pending=%d differences=%d (%v)", n, q, c, pending, mismatch, err)
	}
}

type tradeTestPage struct {
	Source, Day, Cutoff, AsOf string
	Items                     []tradingRow
	Complete                  bool
	Total                     int
	Summary                   tradingSummary
}

func loadTradePage(s *clientFixture, query string, total int) tradeTestPage {
	s.t.Helper()
	w := s.call("GET", "trading/"+query, "", 200)
	var page tradeTestPage
	if err := json.Unmarshal(w.Body.Bytes(), &page); err != nil || page.Items == nil || page.Total != total || page.Complete {
		s.t.Fatalf("%s: rows=%d total=%d expected=%d err=%v", query, len(page.Items), page.Total, total, err)
	}
	return page
}

func TestTradingEffectiveProjection(t *testing.T) {
	s := adminAccounts(t)
	for _, q := range []string{"fills?day=2026-02-29", "fills?source=platform&source=simulation", "orders?source=unknown", "events?from=2026-12-25", "orders?from=2026-12-25T10:00:00Z&to=2026-12-25T09:00:00Z", "orders?page=0", "positions?status=filled", "fills?side=unknown", "details?account=invalid"} {
		s.call("GET", "trading/"+q, "", 400)
	}
	s.call("GET", "trading/unknown", "", 404)
	s.call("POST", "trading/orders", "{}", 404)
	orders := loadTradePage(&s, "orders?size=2&page=2", 26)
	if orders.Cutoff != "1000" || orders.AsOf == "" || orders.Source != "simulation" || orders.Day != tradeDay || len(orders.Items) != 2 ||
		orders.Summary.Quantity != "63" || orders.Summary.Filled != "46" || orders.Summary.Canceled != "11" ||
		orders.Summary.Pending != 1 || orders.Summary.Abnormal != 1 {
		t.Fatalf("wrong summary %+v", orders)
	}
	const base = "account=8001001"
	order := loadTradePage(&s, "orders?"+base+"&fill=8001001-F3", 1).Items[0]
	if order.OrderID != "8001001-O2" || order.Filled != "1" || order.Canceled != "1" {
		t.Fatalf("linked order %+v", order)
	}
	if loadTradePage(&s, "orders?status=rejected", 1).Items[0].Reason == "" {
		t.Fatal("missing rejection")
	}
	loadTradePage(&s, "orders?"+base+"&status=pending", 1)
	loadTradePage(&s, "orders?"+base+"&status=abnormal", 1)
	loadTradePage(&s, "orders?"+base+"&day=2026-12-24&q=O1-D24", 1)
	loadTradePage(&s, "orders?"+base+"&day=2026-12-23", 0)
	loadTradePage(&s, "orders?"+base+"&market=CFFEX&strategy=GRID&venue=internal&contract=IF2701&product=IF", 1)
	loadTradePage(&s, "orders?"+base+"&from=2026-12-25T13:21:04%2B08:00&to=2026-12-25T05:21:04Z", 1)
	loadTradePage(&s, "cancels?"+base+"&order=8001001-O2", 1)
	all := loadTradePage(&s, "fills?size=100", 35)
	if all.Summary.Quantity != "46" {
		t.Fatal("raw/reversal double count")
	}
	corrected := loadTradePage(&s, "fills?"+base+"&status=corrected", 1).Items[0]
	if corrected.Price != "6120.2" || corrected.RawPrice != "6120.0" || corrected.OrderID != "8001001-O3" || corrected.RawQuantity != "2" {
		t.Fatalf("correction %+v", corrected)
	}
	reversed := loadTradePage(&s, "changes?"+base+"&status=reversed", 1).Items[0]
	if reversed.Price != "" || reversed.Quantity != "0" || reversed.RawQuantity != "1" || reversed.Reason == "" {
		t.Fatalf("reversal %+v", reversed)
	}
	lots := loadTradePage(&s, "details?"+base+"&side=卖开", 1)
	if lots.Items[0].FillID != corrected.FillID || lots.Summary.Quantity != "2" {
		t.Fatalf("opening detail %+v", lots)
	}
	loadTradePage(&s, "details?"+base+"&fill=8001001-F5", 0)
	pos := loadTradePage(&s, "positions?"+base+"&contract=IF2701", 1).Items[0]
	if pos.AvgPrice != "4142.15" || pos.Quantity != "4" || pos.Side != "多" {
		t.Fatalf("wrong cost %+v", pos)
	}
	pos = loadTradePage(&s, "positions?"+base+"&side=空", 1).Items[0]
	if pos.AvgPrice != "6120.2" || pos.Quantity != "2" {
		t.Fatalf("incorrect position after replacement %+v", pos)
	}
	if loadTradePage(&s, "positions?"+base+"&order=8001001-O2", 1).Items[0].Quantity != "1" {
		t.Fatal("position filter applied after aggregation")
	}
	life := loadTradePage(&s, "events?order=8001001-O2", 4)
	for n, state := range []string{"submitted", "accepted", "fill", "canceled"} {
		if life.Items[n].Status != state {
			t.Fatalf("event order %+v", life)
		}
	}
	if life.Summary.Quantity != "" {
		t.Fatal("lifecycle event count is not a position")
	}
	rec := loadTradePage(&s, "reconciliation?"+base, 3)
	if rec.Summary.Differences != 3 || rec.Summary.Quantity != "" {
		t.Fatal("counter differences not reflected")
	}
	extra := loadTradePage(&s, "reconciliation?status=extra", 1).Items[0]
	if extra.OrderID != "" || extra.Quantity != "" || extra.CounterQuantity != "1" {
		t.Fatalf("extra %+v", extra)
	}
	if loadTradePage(&s, "reconciliation?status=missing", 1).Items[0].CounterPrice != "" {
		t.Fatal("missing counter price synthesized")
	}
	loadTradePage(&s, "reconciliation?status=difference", 1)
	loadTradePage(&s, "reconciliation?status=matched", 10)
}

func TestTradingAccessScope(t *testing.T) {
	admin, user := accessFixture(t)
	signInOperator(&user, accessPassword)
	loadTradePage(&user, "orders?size=3", 12)
	loadTradePage(&user, "orders?group=量化策略", 2)
	loadTradePage(&user, "orders?account=8001009", 0)
	loadTradePage(&user, "positions?account=8001009", 0)
	loadTradePage(&user, "events?order=8001009-O2", 0)
	admin.call("PUT", "access/roles", `{"name":"核对岗","permissions":["accounts.read"],"version":1,"reason":"取消交易权限"}`, 200)
	user.signInWith("operator01", accessPassword+"-changed")
	user.call("GET", "trading/orders", "", 403)
}

func TestTradingPlatformIsolation(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("viewer")
	const account = "8001012"
	const suffix = "?source=platform&account=8001012"
	empty := loadTradePage(&s, "orders"+suffix, 0)
	if empty.Cutoff != "" || empty.AsOf != "" {
		t.Fatal("unobserved platform status")
	}
	frame := platformFrame{ID: "MEM-20261225-1", Day: tradeDay, Account: account, Market: "SIMX", Product: "DEMO", Contract: "DEMO99",
		Strategy: "MEMSIM", Order: "O-20261225-1", Fill: "F-20261225-701", Price: "99", Side: "买开", At: "2026-12-25T10:00:00+08:00", Lots: 1, Cutoff: 7}
	ingest := func(v platformFrame) error {
		return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error { return ingestPlatformTrade(ctx, tx, v) })
	}
	for range 2 {
		if err := ingest(frame); err != nil {
			t.Fatal(err)
		}
	}
	for _, mutate := range []func(*platformFrame){
		func(x *platformFrame) { x.Cutoff++ }, func(x *platformFrame) { x.ID = "DIFFERENT" }, func(x *platformFrame) { x.Lots = 0 },
		func(x *platformFrame) { x.Price = "99.99" }, func(x *platformFrame) { x.Account = "8001001" }, func(x *platformFrame) { x.At = "bad" },
		func(x *platformFrame) { x.Market = "CFFEX" }, func(x *platformFrame) {
			x.ID = "MEM-20261225-2"
			x.Cutoff--
			x.Order = "O-20261225-2"
			x.Fill = "F-20261225-702"
		},
		func(x *platformFrame) { x.ID = "MEM-20261225-2"; x.Cutoff++; x.Order = "O-20261225-2" },
	} {
		altered := frame
		mutate(&altered)
		if err := ingest(altered); err == nil {
			t.Fatal("accepted changed frame")
		}
	}
	if err := initialize(ctx, db); err != nil {
		t.Fatal(err)
	}
	pos := loadTradePage(&s, "positions"+suffix, 1)
	if pos.Items[0].Quantity != "1" || pos.Items[0].AvgPrice != "99" || pos.Cutoff != "7" || !strings.HasPrefix(pos.AsOf, "2026-12-25T02:00:00") {
		t.Fatalf("invalid platform observation %+v", pos)
	}
	loadTradePage(&s, "reconciliation"+suffix, 0)
	loadTradePage(&s, "positions?source=simulation&account="+account, 0)
	loadTradePage(&s, "orders?source=platform&account=8001001", 0)
	if sample := s.trades(account); len(sample.Positions)+len(sample.Orders)+len(sample.Fills) != 0 {
		t.Fatal("platform leaked into sample")
	}
	frame.Day = "2026-12-28"
	frame.At = "2026-12-28T10:00:00+08:00"
	frame.Cutoff = 1
	frame.ID = "MEM-20261228-1"
	frame.Order = "O-20261228-1"
	frame.Fill = "F-20261228-701"
	if err := ingest(frame); err != nil {
		t.Fatal(err)
	}
	loadTradePage(&s, "orders"+suffix+"&day=2026-12-28", 1)
	loadTradePage(&s, "orders"+suffix, 1)
}
