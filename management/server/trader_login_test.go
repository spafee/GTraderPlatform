package main

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"gtrader/manager/internal/traderlogin"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

func TestDeviceAddresses(t *testing.T) {
	for _, s := range []string{"", "00:00:00:00:00:00", "ff:ff:ff:ff:ff:ff", "01:02:03:04:05:06", "12:34", "00:12:34:56:78:90:12:34"} {
		if canonicalMAC(s) != "" {
			t.Fatalf("accepted invalid address %q", s)
		}
	}
	if canonicalMAC("02-ab-cd-ef-00-01") != "02:AB:CD:EF:00:01" || normalizeDevices([]string{"02-ab-cd-ef-00-01", "02:AB:CD:EF:00:01"}, nil) {
		t.Fatal("MAC canonicalization")
	}
}

func exerciseTraderLogin(t *testing.T, f *fundFixture, order familyOrder) {
	t.Helper()
	a, b := &f.admin, &f.reviewer
	const path = "mandates/devices"
	const allowed = "02:12:34:56:78:AB"
	const other = "02:12:34:56:78:AC"
	pub, key, _ := ed25519.GenerateKey(rand.Reader)
	_, foreign, _ := ed25519.GenerateKey(rand.Reader)
	var book string
	login := func(p traderlogin.Proof, code int) string {
		w := a.call("POST", "trader/login", fundJSON(a, p), code)
		if code != 200 {
			return ""
		}
		var r struct {
			Book      string
			Preferred string
			Expires   time.Time
			Token     string
			Accounts  []string
		}
		if json.Unmarshal(w.Body.Bytes(), &r) != nil || r.Token == "" || r.Preferred != "931002" || r.Expires.After(time.Now().Add(2*time.Hour)) || strings.Join(r.Accounts, ",") != "931002,931003" {
			t.Fatal("unexpected trading scope")
		}
		if r.Book == "" || book != "" && r.Book != book {
			t.Fatal("missing or unstable book")
		}
		book = r.Book
		return r.Token
	}
	request := "first"
	sendRef := func(request, token string, o familyOrder) *httptest.ResponseRecorder {
		req := httptest.NewRequest("POST", "/api/trader/simulate", strings.NewReader(fundJSON(a, map[string]any{"orders": []familyOrder{o}})))
		req.Header.Set("X-GTrader-Request", "1")
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("X-Trading-Book", book)
		req.Header.Set("X-Order-Request", request)
		req.Header.Set("Authorization", "Bearer "+token)
		w := httptest.NewRecorder()
		a.r.ServeHTTP(w, req)
		return w
	}
	send := func(token string, o familyOrder) *httptest.ResponseRecorder { return sendRef(request, token, o) }
	trade := func(token string, o familyOrder, code int) string {
		w := send(token, o)
		if w.Code != code {
			t.Fatalf("simulate %d %.150s", w.Code, w.Body.String())
		}
		return w.Body.String()
	}
	var view deviceView
	read := func() {
		w := a.call("GET", path+"?trader=T01", "", 200)
		view = deviceView{}
		if json.Unmarshal(w.Body.Bytes(), &view) != nil {
			t.Fatal("device view")
		}
	}
	read()
	if !view.Current.Restricted || view.Current.Version != 0 {
		t.Fatal("must default to restricted")
	}
	login(traderlogin.Sign("T01", allowed, key), 401)
	from := time.Now().UTC().Truncate(time.Minute).Add(-time.Hour)
	until := from.Add(2 * time.Hour)
	window := traderWindow{Preferred: "931002", From: &from, Until: &until}
	for _, bad := range []traderWindow{{Preferred: "931001"}, {Preferred: "932999"}, {From: &until, Until: &from}, {From: &from, Until: &from}} {
		a.call("POST", path, fundJSON(a, map[string]any{"trader": "T01", "window": bad, "version": 0, "restricted": true, "addresses": []string{}, "keys": []string{}, "reason": "错误默认账户或时段"}), 400)
	}
	var version int64
	approve := func(on bool, macs []string) {
		body := fundJSON(a, map[string]any{"trader": "T01", "window": window, "restricted": on, "version": version, "addresses": macs, "keys": []string{base64.StdEncoding.EncodeToString(pub)}, "reason": "登记测试终端"})
		b.call("POST", path, body, 403)
		a.call("POST", path, body, 200)
		a.call("POST", path, body, 409)
		read()
		if view.Pending == nil || view.Current.Version != version {
			t.Fatal("pending applied early")
		}
		review := fundJSON(a, map[string]any{"trader": "T01", "version": view.Pending.Version, "decision": "approved", "reason": "独立核验"})
		a.call("POST", path, review, 403)
		b.call("POST", path, review, 200)
		version = view.Pending.Version
		read()
		if view.Pending != nil || view.Current.Restricted != on || view.Current.Version != version {
			t.Fatal("approval not visible")
		}
	}
	window.From, window.Until = &until, nil
	approve(true, []string{allowed})
	login(traderlogin.Sign("T01", allowed, key), 401)
	window.From, window.Until = nil, &from
	approve(true, []string{allowed})
	login(traderlogin.Sign("T01", allowed, key), 401)
	window.From, window.Until = &from, &until
	approve(true, []string{})
	login(traderlogin.Sign("T01", allowed, key), 401)
	approve(true, []string{"02-12-34-56-78-ab", "02:00:00:00:00:01"})
	login(traderlogin.Sign("T01", "", key), 401)
	login(traderlogin.Sign("T01", other, key), 401)
	login(traderlogin.Sign("T01", allowed, foreign), 401)
	login(traderlogin.Sign("T02", allowed, key), 401)
	forged := traderlogin.Sign("T01", other, key)
	forged.MAC = allowed
	login(forged, 401)
	proof := traderlogin.Sign("T01", allowed, key)
	token := login(proof, 200)
	login(proof, 401)
	// Concurrent copies can observe the same receipt or a busy owner.
	// The subsequent request must see exactly one hold.
	start := make(chan struct{})
	results := make(chan *httptest.ResponseRecorder, 8)
	for range cap(results) {
		go func() { <-start; results <- send(token, order) }()
	}
	close(start)
	var first string
	for range cap(results) {
		w := <-results
		if w.Code == 429 {
			continue
		}
		if w.Code != 200 || first != "" && first != w.Body.String() {
			t.Errorf("concurrent receipt %d", w.Code)
		}
		first = w.Body.String()
	}
	if !strings.Contains(first, `"remaining":"398800.00"`) || !strings.Contains(first, `"working":5`) {
		t.Fatal(first)
	}
	old := book
	book = "previous"
	trade(token, order, 409)
	book = old
	different := order
	different.Lots = 1
	trade(token, different, 409)
	if _, err := f.db.Exec(t.Context(), "UPDATE manager_trader_sessions SET expires_at=now()-interval '1 second' WHERE digest=$1", sessionDigest(token)); err != nil {
		t.Fatal(err)
	}
	trade(token, order, 401)
	token = login(traderlogin.Sign("T01", allowed, key), 200)
	if replay := trade(token, order, 200); replay != first {
		t.Fatal("receipt changed across login", replay)
	}
	request = "second"
	if got := trade(token, order, 200); !strings.Contains(got, "本户可用额度不足") {
		t.Fatal("working hold lost", got)
	}
	request = "third"
	if got := trade(token, different, 200); !strings.Contains(got, `"remaining":"278560.00"`) {
		t.Fatal("remaining", got)
	}
	// A second trader may reuse a request number, but cannot reuse cash.
	body := fundJSON(a, map[string]any{"trader": "T03", "window": window, "restricted": true, "addresses": []string{other}, "keys": []string{base64.StdEncoding.EncodeToString(foreign.Public().(ed25519.PublicKey))}, "version": 0, "reason": "第二交易员"})
	w := a.call("POST", path, body, 200)
	var second deviceView
	if json.Unmarshal(w.Body.Bytes(), &second) != nil || second.Pending == nil {
		t.Fatal("no second policy")
	}
	b.call("POST", path, fundJSON(a, map[string]any{"trader": "T03", "version": second.Pending.Version, "decision": "approved", "reason": "复核第二交易员"}), 200)
	peer := login(traderlogin.Sign("T03", other, foreign), 200)
	large := order
	large.Trader = "T03"
	request = "first"
	if got := trade(peer, large, 200); !strings.Contains(got, "本户可用额度不足") || !strings.Contains(got, `"remaining":"278560.00"`) {
		t.Fatal("cross-trader cash", got)
	}
	large.Lots, large.Filled = 1, 1
	request = "fill"
	if got := trade(peer, large, 200); !strings.Contains(got, `"position":1`) {
		t.Fatal(got)
	}
	different.Filled = 1
	if got := trade(token, different, 200); !strings.Contains(got, `"position":2`) || !strings.Contains(got, `"remaining":"38080.00"`) {
		t.Fatal("cross-trader position", got)
	}
	lookup := func(session, ref, action string, filled, code int, expected ...string) {
		t.Helper()
		req := httptest.NewRequest("POST", "/api/trader/orders", strings.NewReader(fundJSON(a, map[string]any{"action": action, "request": ref, "row": 1, "filled": filled})))
		req.Header.Set("X-GTrader-Request", "1")
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("X-Trading-Book", book)
		req.Header.Set("Authorization", "Bearer "+session)
		out := httptest.NewRecorder()
		a.r.ServeHTTP(out, req)
		if out.Code != code {
			t.Fatalf("orders %s %d %.160s", action, out.Code, out.Body.String())
		}
		for _, part := range expected {
			if !strings.Contains(out.Body.String(), part) {
				t.Fatalf("missing %s: %.700s", part, out.Body.String())
			}
		}
	}
	lookup(peer, "third", "cancel", 0, 404)
	lookup(token, "first", "query", 0, 200, `"state":"working"`, `"remaining":"38080.00"`)
	lookup(token, "first", "confirm", 0, 409)
	lookup(token, "first", "cancel", 0, 200, `"state":"pending"`, `"working":5`, `"remaining":"38080.00"`)
	viewPath := "mandates/trading-book?day=" + tradeDay + "&account="
	b.call("GET", viewPath+order.Account, "", 403)
	a.call("GET", viewPath+"x", "", 400)
	checkFunds := func(id string, want ...string) {
		t.Helper()
		got := a.call("GET", viewPath+id, "", 200).Body.String()
		for _, w := range want {
			if !strings.Contains(got, w) {
				t.Fatalf("missing %q in %s", w, got)
			}
		}
	}
	checkFunds(order.Account, `"held":"721440.00"`, `"pending":1`, `"margin":"240000.00"`, `"fee":"480.00"`, `"remaining":"38080.00"`)
	monitor := func(filter string) []orderPicture {
		t.Helper()
		got := a.call("GET", viewPath+order.Account+filter, "", 200)
		var result struct {
			Orders   []orderPicture
			Total    int
			Snapshot string
		}
		if json.Unmarshal(got.Body.Bytes(), &result) != nil || result.Total != len(result.Orders) || result.Snapshot == "" {
			t.Fatal(got.Body.String())
		}
		return result.Orders
	}
	a.call("GET", viewPath+order.Account+"&page=2&snapshot=old", "", 409)
	a.call("GET", viewPath+order.Account+"&state=xx", "", 400)
	if rows := monitor("&filter=first"); len(rows) != 2 || rows[0].State != "pending" || rows[0].Held != "601200.00" || rows[0].Trader != "T01" || rows[1].Trader != "T03" || rows[1].State != "rejected" || rows[1].Held != "" {
		t.Fatal(rows)
	}
	if rows := monitor("&filter=first&state=active"); len(rows) != 1 || rows[0].Working != 5 {
		t.Fatal(rows)
	}
	initial := monitor("&filter=first")
	original := initial[0].Evidence
	if original == nil || original.Grant == "" || original.Receipt == "" || original.Master != "931001" || original.Vendor != "CTP" || original.Fee != "1200.00" || len(original.Sources) != 4 || initial[1].Evidence != nil {
		t.Fatalf("original admission %+v", original)
	}
	lookup(token, "first", "cancel", 0, 200, `"replay":true`)
	lookup(peer, "first", "fill", 1, 404)
	lookup(token, "first", "fill", 0, 400)
	lookup(token, "first", "fill", 6, 409)
	lookup(token, "first", "fill", 1, 200, `"state":"pending"`, `"executed":1`, `"working":4`, `"position":3`, `"remaining":"38080.00"`)
	lookup(token, "first", "fill", 1, 200, `"replay":true`, `"position":3`)
	checkFunds(order.Account, `"held":"601200.00"`, `"margin":"360000.00"`, `"fee":"720.00"`, `"pending":1`)
	lookup(token, "first", "confirm", 0, 409)
	lookup(token, "first", "confirm", 5, 409)
	request = "pending"
	if got := trade(token, different, 200); !strings.Contains(got, "本户可用额度不足") {
		t.Fatal("early release", got)
	}
	token = login(traderlogin.Sign("T01", allowed, key), 200)
	// An approved change between cancel and report affects only new orders.
	fee := sampleRate("fee", "account", "931002", "0.03")
	updateFee := func() {
		id := submitRate(t, a, []rateRule{fee}, 200)
		b.call("POST", "rates/"+id+"/review", `{"decision":"approved","reason":"费率版本联验"}`, 200)
	}
	updateFee()
	lookup(token, "first", "confirm", 2, 200, `"executed":2`, `"cancelled":3`, `"working":0`, `"remaining":"398800.00"`, `"position":4`, `"filledFee":"480.00"`, `"counter":"CN01"`)
	lookup(token, "first", "confirm", 2, 200, `"replay":true`, `"remaining":"398800.00"`)
	lookup(token, "first", "confirm", 1, 409)
	lookup(token, "first", "query", 0, 200, `"state":"cancelled"`)
	if rows := monitor("&filter=first&state=active"); len(rows) != 0 {
		t.Fatal("old working state resurrected", rows)
	}
	if rows := monitor("&filter=first&state=cancelled"); len(rows) != 1 || rows[0].Cancelled != 3 || rows[0].Executed != 2 || rows[0].Fee != "480.00" || rows[0].Held != "0.00" {
		t.Fatal(rows)
	}
	request = "after-release"
	if got := trade(peer, large, 200); !strings.Contains(got, `"remaining":"278320.00"`) || !strings.Contains(got, `"filledFee":"480.00"`) {
		t.Fatal("missing released cash", got)
	}
	lookup(token, "third", "cancel", 0, 200, `"state":"pending"`)
	lookup(token, "third", "confirm", 0, 200, `"remaining":"398560.00"`, `"position":5`)
	fee.Version, fee.Percent = 1, "0.01"
	updateFee()
	// The other child starts with no cash. A reviewed allocation is a
	// redistribution of the same family balance, never a second credit.
	child := order
	child.Account, child.Lots = "931003", 3
	request = "child-zero"
	if got := trade(token, child, 200); !strings.Contains(got, "本户可用额度不足") {
		t.Fatal(got)
	}
	allocate := func(source, target, clientID string) {
		in := fundInput{ClientID: clientID, Kind: "allocation", Account: source, Peer: target, Currency: "CNY", Amount: "500000", Reason: "主子动态额度"}
		item := fundSend(a, fundPreview(a, in, "500000.00"))
		request = clientID + "-pending"
		trade(token, different, 409)
		fundReview(b, item.ID, "approve", 200)
		for _, id := range submitMandates(t, *a, `["931003"]`, tradeDay, "", `"policy":`+mandateFixturePolicy, 200) {
			b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
		}
		if err := receivePermissions(t.Context(), f.db); err != nil {
			t.Fatal(err)
		}
		token = login(traderlogin.Sign("T01", allowed, key), 200)
	}
	declined := fundInput{ClientID: "declined-grant", Kind: "allocation", Account: "931001", Peer: "931003", Currency: "CNY", Amount: "500000", Reason: "拒绝划拨"}
	held := fundSend(a, fundPreview(a, declined, "500000.00"))
	checkFunds("931003", "主子划拨待复核")
	request = "held"
	trade(token, child, 409)
	fundReview(b, held.ID, "reject", 200)
	request = "declined"
	if got := trade(token, child, 200); !strings.Contains(got, "本户可用额度不足") {
		t.Fatal("rejected credit", got)
	}
	allocate("931001", "931003", "grant-to-b")
	checkFunds("931003", "主子资金或成员已变化", `"managed":"500000.00"`, `"base":"0.00"`)
	request = "child-funded"
	if got := trade(token, child, 200); !strings.Contains(got, `"remaining":"139280.00"`) || !strings.Contains(got, `"familyRemaining":"537840.00"`) {
		t.Fatal(got)
	}
	lookup(token, "first", "query", 0, 200, `"remaining":"398560.00"`, `"position":5`)
	checkFunds("931003", "主子资金版本一致", `"held":"360720.00"`, `"remaining":"139280.00"`, `"family":"537840.00"`)
	allocate("931003", "931001", "return-to-master")
	request = "blocked-while-held"
	trade(token, different, 409)
	lookup(token, "child-funded", "query", 0, 200, `"working":3`, `"remaining":"139280.00"`)
	lookup(token, "child-funded", "cancel", 0, 200, `"state":"pending"`)
	lookup(token, "child-funded", "confirm", 0, 200, `"remaining":"500000.00"`)
	request = "child-returned"
	if got := trade(token, child, 200); !strings.Contains(got, "本户可用额度不足") {
		t.Fatal(got)
	}
	token = exerciseRouteSwitch(t, f, order, book, token, func() string { return login(traderlogin.Sign("T01", allowed, key), 200) }, sendRef, lookup)
	after := monitor("&filter=first&state=cancelled")
	if len(after) != 1 || fundJSON(a, after[0].Evidence) != fundJSON(a, original) {
		t.Fatal("admission terms changed", after)
	}
	switched := monitor("&filter=HK01&state=cancelled")
	if len(switched) != 1 || switched[0].Evidence == nil || switched[0].Evidence.Vendor != "TAP" || switched[0].Evidence.Grant == original.Grant {
		t.Fatal("missing historical route", switched)
	}
	request = "partial"
	partial := order
	partial.Lots, partial.Filled = 3, 1
	if got := trade(token, partial, 200); !strings.Contains(got, `"working":2`) || !strings.Contains(got, `"position":6`) {
		t.Fatal(got)
	}
	lookup(token, "partial", "fill", 2, 200, `"working":1`, `"position":7`)
	lookup(token, "partial", "fill", 1, 409)
	lookup(token, "partial", "cancel", 0, 200, `"state":"pending"`, `"executed":2`)
	lookup(token, "partial", "fill", 3, 200, `"state":"filled"`, `"position":8`, `"remaining":"37840.00"`)
	lookup(token, "partial", "fill", 3, 200, `"replay":true`, `"position":8`)
	lookup(token, "partial", "confirm", 2, 409)
	checkFunds(order.Account, `"held":"0.00"`, `"pending":0`, `"remaining":"37840.00"`)
	// A version change on an idle sibling matters even with unchanged totals.
	if _, err := f.db.Exec(t.Context(), "UPDATE manager_fund_balances SET version=version+1 WHERE account_id='931003'"); err != nil {
		t.Fatal(err)
	}
	request = "stale"
	trade(token, different, 409)
	request = "first"
	if trade(token, order, 200) != first {
		t.Fatal("lost original receipt after funding change")
	}
	wrong := order
	wrong.Trader = "T02"
	trade(token, wrong, 403)
	approve(false, []string{})
	lookup(token, "first", "query", 0, 401)
	trade(token, order, 401)
	token = login(traderlogin.Sign("T01", other, key), 200)
	login(traderlogin.Sign("T01", other, foreign), 401)
	approve(true, []string{allowed})
	trade(token, order, 401)
	login(traderlogin.Sign("T01", other, key), 401)
}
