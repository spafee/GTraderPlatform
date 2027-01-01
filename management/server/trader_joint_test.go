package main

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

// One owner, two sibling accounts and two contracts. Every amount below is
// computed from the original prices, independent of the live order monitor.
func TestTraderJointOwner(t *testing.T) {
	f, order := familyFixtureWithPolicy(t, strings.Replace(mandateFixturePolicy, `"deposit"`, `"deposit","overnight"`, 1))
	addSecondContract(t, &f)
	a, b := &f.admin, &f.reviewer
	dsn := fixtureDSN(t, f.db)
	api, stopAPI := splitProcess(t, dsn, "api")
	defer stopAPI()
	a.r, b.r = api, api
	sign := approveSplitTrader(t, a, b, order.Account)
	receive := func() {
		t.Helper()
		if err := receivePermissions(t.Context(), f.db); err != nil {
			t.Fatal(err)
		}
	}
	receive()
	trade, stopTrader := splitProcess(t, dsn, "trader")
	defer stopTrader()
	var token, book string
	client := clientFixture{t: t, cookie: a.cookie, r: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		r.Header.Set("Authorization", "Bearer "+token)
		r.Header.Set("X-Trading-Book", book)
		r.Header.Set("X-Order-Request", r.URL.Query().Get("ref"))
		trade.ServeHTTP(w, r)
	})}
	login := func() {
		t.Helper()
		var session struct{ Token, Book string }
		w := client.call("POST", "trader/login", sign(), 200)
		if json.Unmarshal(w.Body.Bytes(), &session) != nil || session.Token == "" || session.Token == token || session.Book == "" || book != "" && session.Book != book {
			t.Fatal("wrong owner or session")
		}
		token, book = session.Token, session.Book
	}
	login()
	body := func(q familyOrder) string { return fundJSON(a, map[string]any{"orders": []familyOrder{q}}) }
	submit := func(ref string, q familyOrder, want string) {
		t.Helper()
		w := client.call("POST", "trader/simulate?ref="+ref, body(q), 200)
		if !strings.Contains(w.Body.String(), want) {
			t.Fatalf("%s %.900s", ref, w.Body.String())
		}
	}
	old := func(action string, filled int) orderView {
		t.Helper()
		w := client.call("POST", "trader/orders", fundJSON(a, orderControl{Action: action, Request: "old", Row: 1, Filled: &filled}), 200)
		var result struct{ Orders []orderView }
		if json.Unmarshal(w.Body.Bytes(), &result) != nil || len(result.Orders) != 1 || result.Orders[0].Counter != "CN01" || result.Orders[0].Frozen {
			t.Fatalf("old route %.500s", w.Body.String())
		}
		return result.Orders[0]
	}
	first := order
	first.Overnight = true
	submit("old", first, `"remaining":"398800.00"`)
	child := order
	child.Account = "931003"
	submit("zero", child, "本户可用额度不足")
	if o := old("fill", 1); o.FilledFee != "240.00" || o.Working != 4 {
		t.Fatal("first execution", o.FilledFee, o.Working)
	}
	if old("cancel", 0).State != "pending" {
		t.Fatal("missing pending cancel")
	}
	change := fundInput{ClientID: "grant-joint", Kind: "allocation", Account: "931001", Peer: child.Account, Currency: "CNY", Amount: "500000", Reason: "联合接续"}
	move := fundSend(a, fundPreview(a, change, "500000.00"))
	fundReview(b, move.ID, "approve", 200)
	feeID := submitRate(t, a, []rateRule{sampleRate("fee", "account", order.Account, "0.03")}, 200)
	b.call("POST", "rates/"+feeID+"/review", `{"decision":"approved","reason":"旧单费率不变"}`, 200)
	a.call("POST", "counter-accounts", strings.NewReplacer("CN01", "HK01", "CTP", "TAP", "000123", "000456", "USER01", "USER02").Replace(gatewayDraft), 200)
	version := profileFor(a, "931001").Account.Version
	a.call("PUT", "account-links/routes", fmt.Sprintf(`{"account":"931001","version":%d,"direct":false,"routes":[{"market":"CFFEX","counter":"HK01","version":1}],"reason":"联合切换"}`, version), 200)
	policy := strings.NewReplacer(`"deposit"`, `"deposit","strategy","arbitrage","overnight"`, `"IF2701"`, `"IF2701","IF2702"`).Replace(mandateFixturePolicy)
	for _, id := range submitMandates(t, *a, `["931002","931003"]`, tradeDay, "", `"policy":`+policy, 200) {
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
	}
	receive()
	login()
	stopAPI()
	type attempt struct {
		ref, payload, account string
		lots                  int
	}
	send := func(q attempt) *httptest.ResponseRecorder {
		req := httptest.NewRequest("POST", "/api/trader/simulate?ref="+q.ref, strings.NewReader(q.payload))
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("X-GTrader-Request", "1")
		w := httptest.NewRecorder()
		client.r.ServeHTTP(w, req)
		return w
	}
	var requests [8]attempt
	var replies [8]*httptest.ResponseRecorder
	ready, done := make(chan struct{}), make(chan int, len(requests))
	for i := range requests {
		q := order
		q.Mode, q.Strategy, q.Lots = "strategy", fmt.Sprintf("joint-%d", i), 3
		if i%2 == 1 {
			q.Overnight = true
			q.Account, q.Contract, q.Lots, q.Purpose = child.Account, "IF2702", 4, "arbitrage"
		}
		q.Top = &simTop{Sequence: 1, Exchange: q.At, Received: q.At, Bid: 19999, Ask: 20000, BidLots: 10, AskLots: 10}
		requests[i] = attempt{q.Strategy, body(q), q.Account, q.Lots}
		go func() { <-ready; replies[i] = send(requests[i]); done <- i }()
	}
	close(ready)
	for range requests {
		<-done
	}
	wins := map[string]int{}
	busy := 0
	for i, q := range requests {
		w := replies[i]
		// A 429 from the single-owner gate is explicitly unaccepted.
		if w.Code == 429 {
			busy++
			w = send(q)
			replies[i] = w
		}
		var result struct{ Orders []familyDecision }
		if w.Code != 200 || json.Unmarshal(w.Body.Bytes(), &result) != nil || len(result.Orders) != 1 {
			t.Fatalf("%s HTTP %d %.350s", q.ref, w.Code, w.Body.String())
		}
		r := result.Orders[0]
		if r.Account != q.account || r.Strategy != q.ref || r.Counter != "HK01" {
			t.Fatalf("%s %.600s", q.ref, w.Body.String())
		}
		wantFee := "1440.00"
		if q.account == child.Account {
			wantFee = "960.00"
		}
		if r.Quote.Fee.Amount != wantFee {
			t.Fatal(q.ref, r.Quote.Fee.Amount, wantFee)
		}
		if r.Token != "" && r.Working == q.lots && r.Reason == "" {
			wins[q.account]++
		} else if r.Token != "" || r.Working != 0 || r.Reason != "本户可用额度不足" {
			t.Fatal(q.ref, r.Reason, r.Working)
		}
	}
	if wins[order.Account] != 1 || wins[child.Account] != 1 {
		t.Fatal(wins)
	}
	t.Logf("concurrent requests: %d immediately processed, %d explicitly busy and then accepted for processing", len(requests)-busy, busy)
	check := func(id, remaining, held, fee, margin, family string, pending int, quantityWarning string) {
		t.Helper()
		w := client.call("GET", "mandates/trading-book?day="+tradeDay+"&account="+id, "", 200)
		var out struct {
			Rows []struct {
				Master, Remaining, Held, Fee, Margin, Family, Warning, PositionWarning, QuantityWarning string
				Pending                                                                                 int
				Positions                                                                               []positionPicture
			}
		}
		if json.Unmarshal(w.Body.Bytes(), &out) != nil || len(out.Rows) != 1 {
			t.Fatal("missing snapshot")
		}
		row := out.Rows[0]
		if id == order.Account && (len(row.Positions) != 1 || row.Positions[0].OvernightLots != row.Positions[0].Lots || row.Positions[0].OvernightLots == 0) {
			t.Fatal("lost carry lots", row.Positions)
		}
		if row.Master != "931001" || row.Remaining != remaining || row.Held != held || row.Fee != fee || row.Margin != margin || row.Family != family || row.Pending != pending || row.Warning+row.PositionWarning != "" || row.QuantityWarning != quantityWarning {
			t.Fatal(id, row)
		}
	}
	frozen := func() {
		t.Helper()
		check(order.Account, "37360.00", "842400.00", "240.00", "120000.00", "56400.00", 1, "")
		check(child.Account, "19040.00", "480960.00", "0.00", "0.00", "56400.00", 0, "")
	}
	frozen()
	stopTrader()
	trade, stopRestored := splitProcess(t, dsn, "trader")
	defer stopRestored()
	client.call("POST", "trader/orders", `{"action":"query"}`, 401)
	login()
	for i, q := range requests {
		if w := send(q); w.Code != 200 || w.Body.String() != replies[i].Body.String() {
			t.Fatal("changed admission after handoff", q.ref)
		}
	}
	frozen()
	// Remove opening rights while the old cancellation remains pending.
	// A new session may reconcile the old receipt but cannot add risk.
	reviewAPI, stopReview := splitProcess(t, dsn, "api")
	defer stopReview()
	a.r, b.r = reviewAPI, reviewAPI
	profile := profileFor(a, order.Account).Account
	profile.Status = "只平仓"
	updateProfile(a, profile, 200)
	// The token remains valid for B only. Removing A from its scope
	// denies A with 403, while B can still recover the same receipt.
	client.call("POST", "trader/simulate?ref=stale-session", body(order), 403)
	if w := send(requests[1]); w.Code != 200 || w.Body.String() != replies[1].Body.String() {
		t.Fatal("unrelated sibling lost its receipt")
	}
	login()
	submit("new-open", order, "只平仓")
	if o := old("fill", 2); o.State != "pending" || o.FilledFee != "480.00" || o.Working != 3 {
		t.Fatal("late fill repriced", o.State, o.FilledFee, o.Working)
	}
	check(order.Account, "37360.00", "722160.00", "480.00", "240000.00", "56400.00", 1, "当前授权、接收回执或账户版本待核对，仅显示快照用量")
	closeOnly := strings.NewReplacer(`"buy"`, `"sell"`, `"open"`, `"closeToday"`).Replace(mandateFixturePolicy)
	for _, id := range submitMandates(t, *a, `["931002"]`, tradeDay, "", `"policy":`+closeOnly, 200) {
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
	}
	receive()
	check(order.Account, "37360.00", "722160.00", "480.00", "240000.00", "56400.00", 1, "")
	for range 2 {
		if o := old("confirm", 2); o.Cancelled != 3 || o.FilledFee != "480.00" || o.Working != 0 {
			t.Fatal("old cancellation", o.Cancelled, o.FilledFee, o.Working)
		}
		check(order.Account, "398080.00", "361440.00", "480.00", "240000.00", "417120.00", 0, "")
		check(child.Account, "19040.00", "480960.00", "0.00", "0.00", "417120.00", 0, "")
	}
	t.Log("8 observations, 2 accepted, 6 denied; 56400 before confirmation, 417120 after one release")
}
