package main

import (
	"encoding/json"
	"net/http"
	"strings"
	"testing"
	"time"
)

func TestRiskDeskApproval(t *testing.T) {
	f, order := familyFixture(t)
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	a, b := &f.admin, &f.reviewer
	a.call("PUT", "access/roles", `{"name":"资金复核","permissions":["accounts.read","funds.read","mandates.read","rates.read","trades.read","risk.read","review"],"version":2,"reason":"风险复核"}`, 200)
	b.signInWith("operator01", accessPassword+"-changed")
	dsn := fixtureDSN(t, f.db)
	trade, stopTrader := splitProcess(t, dsn, "trader")
	defer stopTrader()
	client := clientFixture{t: t, r: trade}
	client.call("POST", "login", "{}", 404)
	client.call("GET", "me", "", 404)
	sign := approveSplitTrader(t, a, b, order.Account)
	var session struct{ Token, Book string }
	w := client.call("POST", "trader/login", sign(), 200)
	if json.Unmarshal(w.Body.Bytes(), &session) != nil || session.Token == "" || session.Book == "" {
		t.Fatal("missing session")
	}
	authorized := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		r.Header.Set("Authorization", "Bearer "+session.Token)
		r.Header.Set("X-Trading-Book", session.Book)
		r.Header.Set("X-Order-Request", r.URL.Query().Get("ref"))
		trade.ServeHTTP(w, r)
	})
	client.r = authorized
	send := func(ref string, q familyOrder, want string) {
		t.Helper()
		got := client.call("POST", "trader/simulate?ref="+ref, fundJSON(a, map[string]any{"orders": []familyOrder{q}}), 200)
		if !strings.Contains(got.Body.String(), want) {
			t.Fatal(got.Body.String())
		}
	}
	account := riskScope{"simulation", tradeDay, "account", order.Account, "CNY"}
	family := riskScope{"simulation", tradeDay, "family", "931001", "CNY"}
	propose := func(q riskScope, kind, restore string, status int) string {
		t.Helper()
		snap, _ := riskRead(t, a, q, 200)
		return riskSubmit(t, a, snap, riskAction{Kind: kind, Restore: restore}, status)
	}
	old := propose(account, "freeze", "", 200)
	riskDecision(t, b, account, old, "approved", 200)
	propose(account, "deskResume", old, 409)
	pause := propose(account, "deskPause", "", 200)
	riskDecision(t, a, account, pause, "approved", 403)
	send("first", order, `"remaining":"398800.00"`)
	riskDecision(t, b, account, pause, "approved", 200)
	send("blocked", order, "模拟风险限制 #"+pause)
	send("first", order, `"remaining":"398800.00"`)
	step := func(action string, n int, want string) {
		t.Helper()
		got := client.call("POST", "trader/orders", fundJSON(a, orderControl{Action: action, Request: "first", Row: 1, Filled: &n}), 200)
		if !strings.Contains(got.Body.String(), want) {
			t.Fatal(got.Body.String())
		}
	}
	step("query", 0, `"working":5`)
	step("cancel", 0, `"state":"pending"`)
	step("confirm", 2, `"remaining":"759520.00"`)
	group := propose(family, "deskCloseOnly", "", 200)
	riskDecision(t, b, family, group, "approved", 200)
	propose(account, "deskResume", group, 409)
	restore := propose(account, "deskResume", pause, 200)
	riskDecision(t, b, account, restore, "approved", 200)
	propose(account, "deskResume", pause, 409)
	send("stillblocked", order, "模拟风险限制 #"+group)
	release := propose(family, "deskResume", group, 200)
	riskDecision(t, b, family, release, "approved", 200)
	send("next", order, `"remaining":"158320.00"`)
	for deadline := time.Now().Add(6 * time.Second); ; {
		_, one := riskRead(t, a, account, 200)
		_, all := riskRead(t, a, family, 200)
		got := map[string]string{}
		for _, c := range append(one, all...) {
			for _, m := range c.Desk {
				if m.Account != order.Account {
					if m.At != nil || m.Result != "" {
						t.Fatal("unverified account")
					}
					continue
				}
				if m.At != nil {
					got[c.ID] = m.Result + "/" + m.Request + "/" + m.ReleasedBy
				}
			}
		}
		if got[pause] == "blocked/blocked/"+restore && got[group] == "blocked/stillblocked/"+release && got[restore] == "restored/stillblocked/" && got[release] == "restored/next/" {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal(got)
		}
		time.Sleep(100 * time.Millisecond)
	}
}
