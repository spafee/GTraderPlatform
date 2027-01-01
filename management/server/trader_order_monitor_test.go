package main

import (
	"encoding/json"
	"fmt"
	"net/http/httptest"
	"testing"

	"github.com/gin-gonic/gin"
)

func TestTraderOrderMonitor(t *testing.T) {
	d := newTraderDesk(accounts{})
	d.mu.Lock()
	defer d.mu.Unlock()
	appendRow := func(id, request string) {
		d.captureOrder(&bookOrder{request: request, row: 1, order: familyOrder{mandateProbe: mandateProbe{Account: id, Contract: "IF2701"}, Trader: "T01", Lots: 1}, decision: familyDecision{Reason: "拒绝"}})
	}
	for i := 1; i <= 31; i++ {
		appendRow("931002", fmt.Sprint(i))
	}
	appendRow("931003", "foreign")
	d.publishFunds()
	page := func(query string, status int) (string, []orderPicture) {
		t.Helper()
		w := httptest.NewRecorder()
		c, _ := gin.CreateTestContext(w)
		c.Request = httptest.NewRequest("GET", "/api/mandates/trading-book?account=931002&day="+tradeDay+query, nil)
		d.tradingBook(c)
		if w.Code != status {
			t.Fatalf("%d %s", w.Code, w.Body)
		}
		if status != 200 {
			return "", nil
		}
		var out struct {
			Snapshot string
			Total    int
			Orders   []orderPicture
		}
		if json.Unmarshal(w.Body.Bytes(), &out) != nil || out.Total != 31 {
			t.Fatal(w.Body)
		}
		return out.Snapshot, out.Orders
	}
	ver, first := page("&state=rejected", 200)
	if len(first) != 30 || first[0].Request != "31" || first[29].Request != "2" {
		t.Fatal(first)
	}
	appendRow("931002", "new")
	_, second := page("&page=2&snapshot="+ver, 200)
	if len(second) != 1 || second[0].Request != "1" {
		t.Fatal(second)
	}
	d.publishFunds()
	page("&page=2&snapshot="+ver, 409)
}

func TestTraderSignalMonitor(t *testing.T) {
	d := newTraderDesk(accounts{})
	top := &simTop{Bid: 9007199254740993, Ask: 9007199254740994, BidLots: 2, AskLots: 3}
	q := familyOrder{mandateProbe: mandateProbe{Account: "A", Contract: "IF2701"}, Trader: "T", Strategy: "S", Top: top}
	r := familyDecision{observed: true, ticks: 9007199254740993}
	for i := 1; i <= 31; i++ {
		top.Sequence = i
		d.captureSignal(fmt.Sprint(i), q, r)
	}
	q.Account = "B"
	d.captureSignal("foreign", q, r)
	d.publishFunds()
	snap := d.published.Load()
	top.Bid = 0
	query := func(s *deskPicture, path string) gin.H {
		t.Helper()
		w := httptest.NewRecorder()
		c, _ := gin.CreateTestContext(w)
		c.Request = httptest.NewRequest("GET", "/?"+path, nil)
		out, ok := d.monitorOrders(c, s, "A")
		if !ok {
			t.Fatal(w.Body)
		}
		return out
	}
	first := query(snap, "state=signals&filter=S")
	rows := first["observations"].([]*signalPicture)
	if first["total"] != 31 || len(rows) != 30 || rows[0].Sequence != 31 || rows[0].Bid != "9007199254740993" || rows[0].Threshold != "9007199254740993" {
		t.Fatal(first)
	}
	second := query(snap, "state=signals&page=2&snapshot="+first["snapshot"].(string))
	if second["observations"].([]*signalPicture)[0].Request != "1" || query(snap, "state=signals&filter=foreign")["total"] != 0 || query(snap, "")["total"] != 0 || query(snap, "state=rejected")["total"] != 0 {
		t.Fatal("quiet quotes leaked across accounts or became orders")
	}
}

func TestTraderFamilyMonitor(t *testing.T) {
	d := newTraderDesk(accounts{})
	for _, q := range []struct{ account, trader, contract, request, currency string }{
		{"A", "T01", "IF1", "1", "CNY"}, {"A", "T02", "IF1", "1", "CNY"}, {"B", "T01", "IF1", "2", "CNY"}, {"C", "T01", "IF1", "3", "CNY"}, {"A", "T01", "IF2", "4", "CNY"}, {"A", "T01", "IF1", "5", "USD"}, {"A", "T01", "IF1", "6", ""}, {"A", "T01", "IF1", "1", "CNY"},
	} {
		d.appendChange(&orderChange{account: q.account, item: orderPicture{Trader: q.trader, Contract: q.contract, Request: q.request, Currency: q.currency, State: "rejected", Row: 1}})
	}
	d.publishFunds()
	s := d.published.Load()
	buckets := s.familyBuckets(bookBases{"A": {}, "B": {}}, "CNY")
	if len(buckets) != 5 || buckets[0].Orders != 1 || buckets[0].Rejected != 1 {
		t.Fatal(buckets)
	}
	pin := d.pictureID(s)
	lookup := func(role string, snap *deskPicture, path string, status int) {
		t.Helper()
		w := httptest.NewRecorder()
		c, _ := gin.CreateTestContext(w)
		c.Set("principal", principal{Role: role})
		c.Request = httptest.NewRequest("GET", "/?trader=T01&contract=IF1"+path, nil)
		out, ok := d.monitorOrders(c, snap, "A")
		if !ok {
			if status == 200 || w.Code != status {
				t.Fatal(status, w.Code, w.Body)
			}
			return
		}
		if status != 200 || out["total"] != 1 || out["orders"].([]orderPicture)[0].Currency != c.Query("currency") {
			t.Fatal(out)
		}
	}
	lookup("operator", s, "&pin="+pin, 403)
	lookup("admin", s, "", 400)
	lookup("admin", s, "&pin="+pin, 200)
	lookup("admin", s, "&pin="+pin+"&currency=CNY", 200)
	changed := *s
	changed.at = s.at.Add(1)
	lookup("admin", &changed, "&pin="+pin, 409)
}

func TestTraderExecutionPage(t *testing.T) {
	d := newTraderDesk(accounts{})
	add := func(id, trader string, n int, fee string) {
		d.appendChange(&orderChange{account: id, item: orderPicture{Request: "req", Trader: trader, Row: 1, Contract: "X", Lots: 32, Executed: n, Fee: fee, Margin: "0.00"}})
	}
	for n := 1; n <= 31; n++ {
		add("A", "T1", n, fmt.Sprintf("90071992547409.%02d", n))
	}
	add("B", "T1", 11, "1.00")
	add("A", "T2", 2, "3.00")
	add("A", "T1", 31, "90071992547409.31")
	d.publishFunds()
	query := func(path string, code int) gin.H {
		t.Helper()
		w := httptest.NewRecorder()
		c, _ := gin.CreateTestContext(w)
		c.Request = httptest.NewRequest("GET", "/?state=executions"+path, nil)
		got, ok := d.monitorOrders(c, d.published.Load(), "A")
		if ok != (code == 200) || w.Code != code {
			t.Fatal(ok, w.Code, w.Body)
		}
		return got
	}
	first := query("", 200)
	f := first["executions"].([]executionPicture)
	if first["total"] != 32 || len(f) != 30 || f[0].Trader != "T2" || f[1].DeltaFee != "0.01" || f[29].Executed != 3 {
		t.Fatal(first)
	}
	page := "&page=2&snapshot=" + first["snapshot"].(string)
	f = query(page, 200)["executions"].([]executionPicture)
	if len(f) != 2 || f[0].DeltaFee != "0.01" || f[1].DeltaFee != "90071992547409.01" {
		t.Fatal(f)
	}
	if query("&filter=T2", 200)["total"] != 1 {
		t.Fatal("filter")
	}
	add("A", "T1", 32, "0.01")
	d.publishFunds()
	query(page, 409)
	query("", 409)
}
