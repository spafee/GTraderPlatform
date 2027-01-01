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
