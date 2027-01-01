package main

import (
	"encoding/json"
	"fmt"
	"net/http/httptest"
	"strings"
	"testing"
)

// The fixture has 398560 left. An old one-lot hold and at most one
// two-lot strategy order can fit, even across the route revision.
func exerciseRouteSwitch(t *testing.T, f *fundFixture, order familyOrder, book, token string, login func() string,
	send func(string, string, familyOrder) *httptest.ResponseRecorder,
	lookup func(string, string, string, int, int, ...string)) string {
	t.Helper()
	a, b := &f.admin, &f.reviewer
	order.Lots = 1
	submit := func(ref string, q familyOrder, status int, want string) {
		t.Helper()
		w := send(ref, token, q)
		if w.Code != status || !strings.Contains(w.Body.String(), want) {
			t.Fatalf("%s %d %.600s", ref, w.Code, w.Body.String())
		}
	}
	// Two equal-cost contracts exercise distinct Risk/OMS lanes sharing one balance.
	addSecondContract(t, f)
	denied := order
	denied.Contract = "IF2702"
	submit("unapproved-contract", denied, 200, "合约未授权")
	submit("before-switch", order, 200, `"counter":"CN01"`)
	a.call("POST", "counter-accounts", strings.NewReplacer("CN01", "HK01", "CTP", "TAP", "000123", "000456", "USER01", "USER02").Replace(gatewayDraft), 200)
	for _, codes := range []string{`[]`, `["*"]`, `["CN01","CN01"]`, `["cn01"]`} {
		submitMandates(t, *a, `["931002"]`, tradeDay, "", `"policy":{"restrictCounters":true,"counters":`+codes+","+mandateFixturePolicy[1:], 400)
	}
	switchRoute := func(counter, policy, want string) {
		version := profileFor(a, "931001").Account.Version
		a.call("PUT", "account-links/routes", fmt.Sprintf(`{"account":"931001","version":%d,"direct":false,"routes":[{"market":"CFFEX","counter":"%s","version":1}],"reason":"测试主账户切换柜台"}`, version, counter), 200)
		submit("old-session", order, 401, "")
		token = login()
		submit(fmt.Sprintf("before-review-%d", version), order, 200, want)
		for _, id := range submitMandates(t, *a, `["931002","931003"]`, tradeDay, "", `"policy":`+policy, 200) {
			b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
		}
		if err := receivePermissions(t.Context(), f.db); err != nil {
			t.Fatal(err)
		}
	}
	strategy := order
	strategy.Mode, strategy.Strategy, strategy.Lots = "strategy", "S1", 2
	submit("denied-strategy", strategy, 200, "策略或程序化交易未授权")
	switchRoute("HK01", `{"restrictCounters":true,"counters":["HK01"],`+strings.NewReplacer(`"deposit"`, `"deposit","strategy"`, `"IF2701"`, `"IF2701","IF2702"`).Replace(mandateFixturePolicy[1:]), "回执")
	lookup(token, "before-switch", "query", 0, 200, `"counter":"CN01"`, `"working":1`)
	invalid := order
	invalid.Strategy = "S1"
	submit("invalid-strategy", invalid, 400, "")
	type result struct {
		q familyOrder
		w *httptest.ResponseRecorder
	}
	results := make(chan result, 8)
	start := make(chan struct{})
	for i := range cap(results) {
		q := strategy
		if i%2 == 1 {
			q.Contract = "IF2702"
		}
		q.Strategy = fmt.Sprintf("S%d", i)
		go func() { <-start; results <- result{q, send(q.Strategy, token, q)} }()
	}
	close(start)
	all := make([]result, 0, cap(results))
	for range cap(results) {
		all = append(all, <-results)
	}
	winner := ""
	for _, r := range all {
		ref, w := r.q.Strategy, r.w
		// Only explicitly unaccepted requests are resubmitted, same identity and body.
		if w.Code == 429 {
			w = send(ref, token, r.q)
		}
		body := w.Body.String()
		if w.Code != 200 || !strings.Contains(body, `"strategy":"`+ref+`"`) || !strings.Contains(body, `"counter":"HK01"`) || !strings.Contains(body, `"remaining":"37840.00"`) {
			t.Fatalf("%s %d %.700s", ref, w.Code, body)
		}
		if strings.Contains(body, `"working":2`) {
			if winner != "" {
				t.Fatal("multiple reservations", winner, ref)
			}
			winner = ref
			strategy.Contract = r.q.Contract
		} else if !strings.Contains(body, "本户可用额度不足") {
			t.Fatal(body)
		}
	}
	if winner == "" {
		t.Fatal("no accepted strategy")
	}
	// Apply the strategy filter before pagination. It never confers a grant.
	for _, tc := range []struct {
		strategy    string
		skip, count int
	}{{winner, 0, 1}, {winner, 1, 0}, {"absent", 0, 0}} {
		body := fundJSON(a, map[string]any{"action": "query", "strategy": tc.strategy, "offset": tc.skip})
		req := httptest.NewRequest("POST", "/api/trader/orders", strings.NewReader(body))
		req.Header.Set("X-GTrader-Request", "1")
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("X-Trading-Book", book)
		req.Header.Set("Authorization", "Bearer "+token)
		out := httptest.NewRecorder()
		a.r.ServeHTTP(out, req)
		var result struct{ Orders []orderView }
		if out.Code != 200 || json.Unmarshal(out.Body.Bytes(), &result) != nil || len(result.Orders) != tc.count || tc.count == 1 && result.Orders[0].Order.Strategy != winner {
			t.Fatalf("strategy query %d %.240s", out.Code, out.Body.String())
		}
	}
	strategy.Strategy = "changed"
	submit(winner, strategy, 409, "内容不一致")
	lookup(token, "before-switch", "cancel", 0, 200, `"counter":"CN01"`)
	lookup(token, "before-switch", "confirm", 0, 200, `"counter":"CN01"`, `"remaining":"158080.00"`)
	switchRoute("CN01", mandateFixturePolicy, "柜台账户未授权")
	// The winning contract is nondeterministic. Isolate each denial
	// by selecting the instrument explicitly after the route switch.
	strategy.Contract = "IF2702"
	submit("revoked-contract", strategy, 200, "合约未授权")
	strategy.Contract = order.Contract
	submit("revoked-strategy", strategy, 200, "策略或程序化交易未授权")
	lookup(token, winner, "cancel", 0, 200, `"counter":"HK01"`, `"strategy":"`+winner+`"`)
	lookup(token, winner, "confirm", 0, 200, `"counter":"HK01"`, `"remaining":"398560.00"`)
	return token
}

func addSecondContract(t *testing.T, f *fundFixture) {
	t.Helper()
	if _, err := f.db.Exec(t.Context(), `
 INSERT INTO manager_ops_contract(code,product,expires,multiplier,tick)
 SELECT 'IF2702',product,expires+28,multiplier,tick FROM manager_ops_contract WHERE code='IF2701';
 INSERT INTO manager_ops_lifecycle(contract,day,stage,note)
 SELECT 'IF2702',day,stage,note FROM manager_ops_lifecycle WHERE contract='IF2701';
 INSERT INTO manager_ops_rule(contract,day,minlots,maxlots,lowerlimit,upperlimit)
 SELECT 'IF2702',day,minlots,maxlots,lowerlimit,upperlimit FROM manager_ops_rule WHERE contract='IF2701'`); err != nil {
		t.Fatal(err)
	}
}
