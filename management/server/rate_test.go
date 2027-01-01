package main

import (
	"encoding/json"
	"math/big"
	"strings"
	"testing"
)

func rateFixture(t *testing.T) (clientFixture, clientFixture) {
	t.Helper()
	admin := clientFixture{t: t, r: testRouter(t, testDB(t))}
	admin.signIn("admin")
	admin.call("POST", "access/roles", `{"name":"费率复核","permissions":["accounts.read","rates.read","review"],"reason":"复核"}`, 200)
	admin.call("POST", "access/groups", `{"name":"费率复核组","role":"费率复核","allAccounts":true,"reason":"分配范围"}`, 200)
	admin.call("POST", "access/users", `{"username":"ratechecker","password":"`+testPassword("ratechecker")+"1"+`","group":"费率复核组","enabled":true,"reason":"复核"}`, 200)
	checker := clientFixture{t: t, r: admin.r}
	checker.firstLogin("ratechecker", testPassword("ratechecker")+"1")
	return admin, checker
}
func sampleRate(kind, scope, target, percent string) rateRule {
	return rateRule{rateSelector: rateSelector{Kind: kind, Scope: scope, Target: target, Currency: "CNY", Start: "2026-12-25", Side: "any", Hedge: "any", Holding: "any", Event: "any", Action: "any", Mode: "single"}, Percent: percent, Fixed: "0", Minimum: "0", Discount: "0", Rebate: "0"}
}
func submitRate(t *testing.T, c *clientFixture, rules []rateRule, status int) string {
	t.Helper()
	body := bulkBody(t, map[string]any{"rules": rules, "reason": "模拟费率核对"})
	resp := c.call("POST", "rates", body, status)
	if status != 200 {
		return ""
	}
	var output struct{ ID string }
	if err := json.Unmarshal(resp.Body.Bytes(), &output); err != nil || output.ID == "" {
		t.Fatalf("bad proposal %s", resp.Body)
	}
	return output.ID
}
func TestRateReviewAndTrial(t *testing.T) {
	admin, checker := rateFixture(t)
	in := rateTrial{Account: "8001001", Contract: "IF2701", Day: "2026-12-25", Price: "100", Lots: 2, Side: "long", Hedge: "spec", Holding: "day", Event: "normal", Action: "open", Mode: "single"}
	trial := func() rateResult {
		t.Helper()
		var out rateResult
		resp := admin.call("POST", "rates/trial", bulkBody(t, in), 200)
		if err := json.Unmarshal(resp.Body.Bytes(), &out); err != nil {
			t.Fatal(err)
		}
		return out
	}
	rules := []rateRule{
		sampleRate("margin", "exchange", "CFFEX", "12"),
		sampleRate("margin", "system", "", "25"),
		sampleRate("margin", "account", "8001001", "1"),
		sampleRate("fee", "exchange", "CFFEX", "0.002"),
		sampleRate("fee", "account", "8001001", "0"),
	}
	rules[4].Fixed = "2.50"
	rules[4].Discount = "10"
	rules[4].Rebate = "20"
	submitRate(t, &checker, rules, 403)
	id := submitRate(t, &admin, rules, 200)
	submitRate(t, &admin, rules, 409)
	const approve = `{"decision":"approved","reason":"独立复核通过"}`
	preview := func() rateImpact {
		t.Helper()
		var result rateImpact
		w := checker.call("POST", "rates/trial?id="+id, bulkBody(t, in), 200)
		if err := json.Unmarshal(w.Body.Bytes(), &result); err != nil || result.Batch != id {
			t.Fatal(w.Body.String())
		}
		return result
	}
	initial := preview()
	if initial.MarginDelta != "" || initial.Before.Margin.Amount != "" || initial.After.Margin.Amount != "7200.00" || initial.After.Fee.Amount != "4.80" {
		t.Fatal(initial)
	}
	path := "rates/" + id + "/review"
	admin.call("POST", path, approve, 403)
	if out := trial(); out.Margin.Amount != "" || out.Margin.Missing == "" || out.Fee.Amount != "" {
		t.Fatal("unapproved rules or account drafts became effective")
	}
	list := checker.call("GET", "rates?state=pending&q=CFFEX", "", 200)
	if !strings.Contains(list.Body.String(), `"total":1`) {
		t.Fatal(list.Body.String())
	}
	checker.call("POST", path, approve, 200)
	checker.call("POST", path, approve, 409)
	checker.call("POST", "rates/trial?id="+id, bulkBody(t, in), 409)
	out := trial()
	if out.Margin.Amount != "7200.00" || out.Fee.Amount != "4.80" || out.Margin.Company == nil || out.Margin.Company.Rule.Scope != "account" || out.Margin.Floor == nil || out.Margin.Floor.Batch != id {
		t.Fatalf("floor, layered source or rebates incorrect: %+v", out)
	}
	in.Day = "2026-12-24"
	if trial().Margin.Amount != "" {
		t.Fatal("future proposal affected prior day")
	}
	in.Day = "2026-12-25"
	next := rules[2]
	next.Version = 1
	next.Percent = "18"
	next.End = "2026-12-25"
	id = submitRate(t, &admin, []rateRule{next}, 200)
	proposed := preview()
	if proposed.Before.Margin.Amount != "7200.00" || proposed.After.Margin.Amount != "10800.00" || proposed.MarginDelta != "3600.00" || proposed.FeeDelta != "0.00" || trial().Margin.Amount != "7200.00" {
		t.Fatal(proposed)
	}
	in.Day = "2026-12-26"
	if preview().After.Margin.Amount != "15000.00" {
		t.Fatal("expired revision resurrected prior price")
	}
	in.Day = "2026-12-25"
	checker.call("POST", "rates/"+id+"/review", approve, 200)
	if trial().Margin.Amount != "10800.00" {
		t.Fatal("approved revision not selected")
	}
	in.Day = "2026-12-26"
	if trial().Margin.Amount != "15000.00" {
		t.Fatal("expired revision resurrected or failed to use underlying scope")
	}
	submitRate(t, &admin, []rateRule{next}, 409)
	readAudit(t, &admin, "action=复核费率申请", 2)
}

func TestRateBatchAtomicityAndScope(t *testing.T) {
	admin, checker := rateFixture(t)
	rule := sampleRate("margin", "account", "8001001", "15")
	invalid := sampleRate("margin", "account", "999999999999", "12")
	submitRate(t, &admin, []rateRule{rule, invalid}, 404)
	submitRate(t, &admin, []rateRule{rule, rule}, 400)
	if resp := admin.call("GET", "rates", "", 200); !strings.Contains(resp.Body.String(), `"total":0`) {
		t.Fatal("partial batch committed")
	}
	id := submitRate(t, &admin, []rateRule{rule}, 200)
	admin.call("PUT", "access/groups", `{"name":"费率复核组","role":"费率复核","allAccounts":false,"accounts":["8001002"],"groups":[],"version":1,"reason":"仅授权单户"}`, 200)
	checker.signInWith("ratechecker", testPassword("ratechecker")+"1-changed")
	if resp := checker.call("GET", "rates", "", 200); !strings.Contains(resp.Body.String(), `"total":0`) {
		t.Fatal("restricted operator saw another account")
	}
	checker.call("POST", "rates/"+id+"/review", `{"decision":"approved","reason":"测试"}`, 404)
	checker.call("POST", "rates/trial?id="+id, `{"account":"8001002","contract":"IF2701","day":"2026-12-25","side":"long","hedge":"spec","holding":"day","event":"normal","action":"open","price":"100","lots":1,"mode":"single"}`, 404)
	checker.call("POST", "rates/trial", `{"account":"8001001","contract":"IF2701","day":"2026-12-25","side":"long","hedge":"spec","holding":"day","event":"normal","action":"open","price":"100","lots":1,"mode":"single"}`, 404)
}

func TestRateTierMinimumAndPrecedence(t *testing.T) {
	floor := sampleRate("fee", "exchange", "CFFEX", "0")
	floor.Fixed = "0.005"
	standard := sampleRate("fee", "contract", "IF2701", "2")
	closeToday := standard
	closeToday.Action = "closeToday"
	closeToday.Minimum = "2"
	closeToday.Tiers = []rateTier{{Lots: 2, Percent: "0.01", Fixed: "0.2"}}
	in := rateTrial{Day: "2026-12-25", Action: "closeToday", Mode: "single", Lots: 3}
	quote, _, err := quoteRate([]rateCandidate{{"1", floor}, {"2", standard}, {"3", closeToday}}, in, "fee", big.NewRat(500, 1), 2, "half_even")
	if err != nil || quote.Amount != "2.02" || quote.Company == nil || quote.Company.Tier != 2 {
		t.Fatalf("minimum, tier, rounding: %+v %v", quote, err)
	}
	floor.Percent = "1e-6"
	if floor.validate() == nil {
		t.Fatal("accepted non-decimal rate")
	}
}

func TestRateCombinationModesAndRejectedAdjustments(t *testing.T) {
	admin, checker := rateFixture(t)
	in := rateTrial{Account: "8001001", Contract: "IF2701", Day: "2026-12-25", Price: "100", Lots: 1, Side: "long", Hedge: "spec", Holding: "night", Event: "delivery", Action: "open", Mode: "larger", Pair: "IF2701", PairPrice: "100", PairLots: 2}
	trial := func() rateResult {
		t.Helper()
		var out rateResult
		resp := admin.call("POST", "rates/trial", bulkBody(t, in), 200)
		if err := json.Unmarshal(resp.Body.Bytes(), &out); err != nil {
			t.Fatal(err)
		}
		return out
	}
	long := sampleRate("margin", "exchange", "CFFEX", "10")
	long.Mode, long.Side = "larger", "long"
	short := long
	short.Side, short.Percent = "short", "12"
	spread := sampleRate("margin", "exchange", "CFFEX", "5")
	spread.Mode, spread.Instrument, spread.Pair = "spread", "IF2701", "IC2701"
	adj := sampleRate("margin", "contract", "IF2701", "20")
	adj.Event, adj.Mode = "holiday", "larger"
	approve := func(rules ...rateRule) {
		t.Helper()
		id := submitRate(t, &admin, rules, 200)
		checker.call("POST", "rates/"+id+"/review", `{"decision":"approved","reason":"批准测试"}`, 200)
	}
	approve(long)
	if out := trial(); out.Margin.Amount != "" || out.Margin.Missing == "" {
		t.Fatal("missing short side concealed")
	}
	approve(short, spread, adj)
	if out := trial(); out.Margin.Amount != "7200.00" || out.Margin.Side != "short" || out.Opposite == nil || out.Opposite.Amount != "3000.00" {
		t.Fatalf("wrong larger-side selection %+v", out)
	}
	in.Event = "holiday"
	if trial().Margin.Amount != "12000.00" {
		t.Fatal("holiday adjustment ignored")
	}
	in.Mode, in.Pair, in.PairLots = "spread", "IC2701", 1
	if trial().Margin.Amount != "2500.00" {
		t.Fatal("wrong spread notional")
	}
	spread.Version = 1
	spread.Percent = "40"
	id := submitRate(t, &admin, []rateRule{spread}, 200)
	checker.call("POST", "rates/"+id+"/review", `{"decision":"rejected","reason":"退回"}`, 200)
	if trial().Margin.Amount != "2500.00" {
		t.Fatal("rejected spread displaced an approved version")
	}
	approve(spread)
	if trial().Margin.Amount != "20000.00" {
		t.Fatal("approved revision after rejection not selected")
	}
	in.PairLots = 3
	admin.call("POST", "rates/trial", bulkBody(t, in), 400)
}
