package main

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"strings"
	"testing"

	"gtrader/manager/internal/deskrouter"
)

// One owner, two sibling accounts and two contracts. Every amount below is
// computed from the original prices, independent of the live order monitor.
func TestTraderJointOwner(t *testing.T) {
	f, order := emptyFamily(t, strings.Replace(mandateFixturePolicy, `"deposit"`, `"deposit","overnight"`, 1))
	addSecondContract(t, &f)
	a, b := &f.admin, &f.reviewer
	dsn := fixtureDSN(t, f.db)
	api, stopAPI := splitProcess(t, dsn, "api")
	defer stopAPI()
	a.r, b.r = api, api
	for _, id := range submitMandates(t, *a, `["931001"]`, tradeDay, "", `"policy":`+mandateFixturePolicy, 200) {
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
	}
	balances := func(master, first, second string) {
		t.Helper()
		for id, want := range map[string]string{"931001": master, "931002": first, "931003": second} {
			r := fundBooks(a, id, "CNY", 1)[0]
			if r.Available != want || r.Balance != want || r.Equity != want {
				t.Fatal("unexpected funding", id, r.Available, r.Balance, r.Equity, want)
			}
		}
	}
	balances("0.00", "0.00", "0.00")
	deposit := fundInput{ClientID: "joint-capital", Kind: "deposit", Account: "931001", Currency: "CNY", Amount: "1500000", Reason: "联验主账户入金"}
	dep := fundSend(a, fundPreview(a, deposit, "0"))
	balances("0.00", "0.00", "0.00")
	fundReview(b, dep.ID, "approve", 200)
	balances("1500000.00", "0.00", "0.00")
	initial := fundInput{ClientID: "joint-first", Kind: "allocation", Account: "931001", Peer: order.Account, Currency: "CNY", Amount: "1000000", Reason: "首次分配"}
	allocation := fundSend(a, fundPreview(a, initial, "1000000.00"))
	fundReview(b, allocation.ID, "approve", 200)
	balances("500000.00", "1000000.00", "0.00")
	t.Log("reviewed master deposit 1500000 and first allocation 1000000")
	setMasterRange := func(contract string) string {
		t.Helper()
		payload := `"policy":{"childScope":"restrict",` + strings.Replace(mandateFixturePolicy, "IF2701", contract, 1)[1:]
		id := submitMandates(t, *a, `["931001"]`, tradeDay, "", payload, 200)[0]
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
		return id
	}
	setMasterRange("IF2701")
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
	// Stop each router before its test context is cancelled. Each planned
	// replacement uses new ports assigned by the OS.
	stopRouter := func() {}
	defer func() { stopRouter() }()
	route := func(api, trade *splitHandler) http.Handler {
		stopRouter()
		t.Helper()
		if binary := os.Getenv("MANAGER_TEST_ROUTER"); binary != "" {
			gateway, stop := splitRouter(t, binary, api, trade)
			stopRouter = stop
			return gateway
		}
		h, err := deskrouter.New(api.port, trade.port)
		if err != nil {
			t.Fatal(err)
		}
		return h
	}
	gateway := route(api, trade)
	a.r, b.r = gateway, gateway
	a.call("GET", "me", "", 200)
	var token, book string
	client := clientFixture{t: t, cookie: a.cookie, r: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		r.Header.Set("Authorization", "Bearer "+token)
		r.Header.Set("X-Trading-Book", book)
		r.Header.Set("X-Order-Request", r.URL.Query().Get("ref"))
		gateway.ServeHTTP(w, r)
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
	unauthorized := order
	unauthorized.Contract = "IF2702"
	submit("blocked-contract", unauthorized, "合约未授权")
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
	client.call("POST", "trader/simulate?ref=pending-allocation", body(child), 409)
	fundReview(b, move.ID, "approve", 200)
	balances("0.00", "1000000.00", "500000.00")
	extra := change
	extra.ClientID, extra.Amount = "joint-over-limit", "0.01"
	if w := a.call("POST", "funds/preview", fundJSON(a, extra), 400); !strings.Contains(w.Body.String(), "可用资金不足") {
		t.Fatal("unexpected over-allocation response")
	}
	if w := a.call("GET", "mandates/trader-accounts?trader=T01&day="+tradeDay, "", 200); strings.Count(w.Body.String(), "已接收，须逐单核验") != 2 {
		t.Fatal("lost permission after allocation", w.Body.String())
	}
	within := child
	within.Lots, within.Cancel = 1, true
	submit("newly-funded", within, `"cancelled":1`)
	t.Log("A and B retained their original grants, rejected excess 0.01, B admitted one lot after funding")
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
	submit("route-needs-master", order, "主账户交易范围已失效")
	parent := setMasterRange("*")
	receive()
	stopAPI()
	a.call("GET", "me", "", 502)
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
		if r.Account != q.account || r.Strategy != q.ref || r.Counter != "HK01" || r.MasterScope == nil || r.MasterScope.Grant != parent || r.MasterScope.Receipt == "" {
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
	familyPath := "mandates/trading-book?day=" + tradeDay + "&account=931001&view=family&currency=CNY"
	var prev string
	frozen := func() {
		w := client.call("GET", familyPath, "", 200)
		var m monitorFamily
		if json.Unmarshal(w.Body.Bytes(), &m) != nil || m.Pin == "" || m.Basis != "" || m.Remaining != "56400.00" || len(m.Members) != 3 {
			t.Fatalf("missing family %.550s", w.Body)
		}
		pending, denied, working := 0, 0, 0
		for _, g := range m.Buckets {
			if g.Currency != "CNY" {
				continue
			}
			pending += g.Pending
			denied += g.Rejected
			working += g.Working
			path := "mandates/trading-book?day=" + tradeDay + "&account=" + g.Account + "&trader=" + g.Trader + "&contract=" + g.Contract + "&currency=CNY&pin="
			if prev != "" {
				client.call("GET", path+prev, "", 409)
			}
			detail := client.call("GET", path+m.Pin, "", 200)
			var v struct {
				Orders []orderPicture
				Total  int
			}
			if json.Unmarshal(detail.Body.Bytes(), &v) != nil || v.Total != g.Orders || len(v.Orders) != g.Orders {
				t.Fatal("wrong detail count", g)
			}
			for _, r := range v.Orders {
				if r.Trader != g.Trader || r.Contract != g.Contract || r.Currency != "CNY" {
					t.Fatal("wrong detail", g)
				}
			}
		}
		if pending != 1 || denied != 7 || working != 4+3+4 {
			t.Fatal("wrong family buckets", m.Buckets)
		}
		prev = m.Pin
		t.Helper()
		check(order.Account, "37360.00", "842400.00", "240.00", "120000.00", "56400.00", 1, "")
		check(child.Account, "19040.00", "480960.00", "0.00", "0.00", "56400.00", 0, "")
	}
	frozen()
	stopTrader()
	trade, stopRestored := splitProcess(t, dsn, "trader")
	defer stopRestored()
	gateway = route(api, trade)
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
	gateway = route(reviewAPI, trade)
	a.r, b.r = gateway, gateway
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
	// Removing and restoring a binding is not a financial edit. A later
	// allocation hold and release must not restore the earlier authorization.
	bind := func(traders string) {
		t.Helper()
		v := profileFor(a, child.Account).Account.Version
		a.call("PUT", "accounts/"+child.Account+"/bindings", fmt.Sprintf(`{"version":%d,"traders":%s,"funds":[],"counters":[],"reason":"核验撤权边界"}`, v, traders), 200)
	}
	bind(`["T03"]`)
	client.call("POST", "trader/simulate?ref=unbound", body(within), 403)
	bind(`["T01","T03"]`)
	refund := fundInput{ClientID: "joint-release", Kind: "allocation", Account: child.Account, Peer: "931001", Currency: "CNY", Amount: "1", Reason: "验证撤权后划拨不恢复授权"}
	hold := fundSend(a, fundPreview(a, refund, "1.00"))
	fundReview(b, hold.ID, "reject", 200)
	client.call("POST", "trader/simulate?ref=stale-binding", body(within), 403)
	login()
	submit("stale-grant", within, "缺少授权回执或账户版本已变更")
	if w := a.call("GET", "mandates/trader-accounts?trader=T01&day="+tradeDay, "", 200); strings.Count(w.Body.String(), "账户已变更") != 1 {
		t.Fatal("stale mandate restored", w.Body.String())
	}
	t.Log("rebinding and a subsequent hold/release did not restore the old session or grant")
	t.Log("8 observations, 2 accepted, 6 denied; 56400 before confirmation, 417120 after one release")
}
