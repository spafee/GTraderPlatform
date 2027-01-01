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
