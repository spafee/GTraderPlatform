package main

import (
	"encoding/json"
	"fmt"
	"os"
	"strings"
	"testing"
)

func familyFixture(t *testing.T) (fundFixture, familyOrder) {
	return familyFixtureWithPolicy(t, mandateFixturePolicy)
}
func familyFixtureWithPolicy(t *testing.T, policy string) (fundFixture, familyOrder) {
	t.Helper()
	f, q := emptyFamily(t, policy)
	_, err := f.db.Exec(t.Context(), `UPDATE manager_fund_balances SET equity=CASE account_id WHEN '931001' THEN 500000 WHEN '931002' THEN 1000000 ELSE 0 END,balance=CASE account_id WHEN '931001' THEN 500000 WHEN '931002' THEN 1000000 ELSE 0 END WHERE account_id IN ('931001','931002','931003')`)
	if err != nil {
		t.Fatal(err)
	}
	return f, q
}

func emptyFamily(t *testing.T, policy string) (fundFixture, familyOrder) {
	t.Helper()
	if os.Getenv("MANAGER_MARKET_SOURCE") == "" {
		t.Skip("requires isolated manager_market_source")
	}
	f := fundSetup(t)
	a, b := &f.admin, &f.reviewer
	a.call("PUT", "access/roles", `{"name":"资金复核","permissions":["accounts.read","funds.read","mandates.read","rates.read","review"],"version":1,"reason":"独立核账复核"}`, 200)
	b.signInWith("operator01", accessPassword+"-changed")
	b.call("POST", "mandates/family", "{}", 403)
	a.call("POST", "counter-accounts", gatewayDraft, 200)
	open := func(id, level, parent string) {
		a.call("POST", "accounts", bulkBody(t, map[string]string{"id": id, "level": level, "purpose": "交易账户", "parent": parent, "name": "联验", "group": "自营交易", "status": "正常", "type": "测试", "marginRate": "16", "openRate": "0.2", "closeRate": "0", "todayRate": "0.31", "reason": "联验"}), 200)
	}
	open("931001", "主账户", "")
	a.call("PUT", "account-links/routes", `{"account":"931001","version":1,"direct":false,"routes":[{"market":"CFFEX","counter":"CN01","version":1}],"reason":"路由"}`, 200)
	for _, id := range []string{"931002", "931003"} {
		open(id, "子账户", "931001")
		a.call("PUT", "accounts/"+id+"/bindings", `{"version":1,"traders":["T01","T03"],"funds":[],"counters":[],"reason":"授权"}`, 200)
	}
	for _, id := range submitMandates(t, *a, `["931002","931003"]`, tradeDay, "", `"policy":`+policy, 200) {
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
	}
	id := submitRate(t, a, []rateRule{sampleRate("margin", "exchange", "CFFEX", "10"), sampleRate("fee", "exchange", "CFFEX", "0.01"), sampleRate("margin", "system", "", "10"), sampleRate("fee", "system", "", "0.01")}, 200)
	b.call("POST", "rates/"+id+"/review", `{"decision":"approved","reason":"复核"}`, 200)
	var q familyOrder
	if err := json.Unmarshal([]byte(mandateTestAt), &q); err != nil {
		t.Fatal(err)
	}
	q.Account, q.Trader, q.Price, q.Lots = "931002", "T01", "4000", 5
	return f, q
}
func TestFamilyAdmission(t *testing.T) {
	f, q := familyFixture(t)
	a, b := &f.admin, &f.reviewer
	var err error
	check := func(orders ...familyOrder) []familyDecision {
		t.Helper()
		w := a.call("POST", "mandates/family", bulkBody(t, map[string]any{"orders": orders}), 200)
		var result struct {
			Orders  []familyDecision
			Offline bool
		}
		if json.Unmarshal(w.Body.Bytes(), &result) != nil || !result.Offline || len(result.Orders) != len(orders) {
			t.Fatal(w.Body.String())
		}
		return result.Orders
	}
	if r := check(q)[0]; !strings.Contains(r.Reason, "回执") {
		t.Fatal(r.Reason)
	}
	if err = receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	path := "mandates/trader-accounts?trader=T01&day=" + tradeDay
	b.call("GET", path, "", 403)
	if w := a.call("GET", path, "", 200); strings.Count(w.Body.String(), "已接收，须逐单核验") != 2 {
		t.Fatal(w.Body.String())
	}
	desk := newTraderDesk(accounts{f.db})
	if err = desk.resume(t.Context()); err != nil {
		t.Fatal(err)
	}
	a.r = routerWithDesk(f.db, &sessions{db: f.db}, "", desk)
	b.r = a.r
	exerciseTraderLogin(t, &f, q)
	verifyFamilyRestart(t, &f, desk)
	z, x, y, h := q, q, q, q
	z.Account = "931003"
	x.Trader = "T02"
	y.Direction = "sell"
	h.Filled, h.Cancel = 2, true
	rows := check(q, q, z, x, y, h)
	if rows[0].Token != "1" || rows[0].Counter != "CN01" || rows[0].Remaining != "398800.00" || rows[0].FamilyRemaining != "898800.00" || rows[0].Receipt == "" {
		t.Fatalf("first %+v", rows[0])
	}
	for i, msg := range []string{"额度不足", "额度不足", "交易员", "方向", "额度不足"} {
		if !strings.Contains(rows[i+1].Reason, msg) {
			t.Fatal(i, rows[i+1].Reason)
		}
	}
	small := q
	small.Lots = 3
	rows = check(h, small)
	if rows[0].FilledFee != "480.00" || rows[1].Token != "2" || rows[1].Remaining != "398800.00" {
		t.Fatal(rows)
	}
	// Reserve all orders before releasing an acknowledged cancellation.
	cancel := q
	cancel.Cancel = true
	rows = check(cancel, q)
	if rows[0].Cancelled != 5 || rows[0].Remaining != "1000000.00" || !strings.Contains(rows[1].Reason, "额度不足") {
		t.Fatal(rows)
	}
	full := q
	full.Filled = 5
	rows = check(full, small)
	if rows[0].Position != 5 || rows[0].Executed != 5 || rows[1].Working != 3 || rows[1].Position != 5 {
		t.Fatal(rows)
	}
	// Later batches can spend confirmed releases, never unconfirmed ones.
	next, third := full, small
	next.Batch, third.Batch = 2, 3
	rows = check(h, q, next, third)
	if rows[0].Remaining != "759520.00" || rows[0].Position != 2 || rows[1].Token != "" ||
		rows[2].Token != "2" || rows[2].Position != 7 || rows[2].Remaining != "158320.00" ||
		rows[3].Token != "" || rows[3].Position != 7 || rows[3].FamilyRemaining != "658320.00" {
		t.Fatal(rows)
	}
	// An entirely filtered batch must not clear prior reservations.
	skipped := x
	skipped.Batch = 2
	rows = check(full, skipped, third)
	if rows[1].Reason == "" || rows[2].Batch != 3 || rows[2].Position != 5 || rows[2].Remaining != "38080.00" {
		t.Fatal(rows)
	}
	rows = check(q, next)
	if rows[0].Working != 5 || rows[1].Token != "" || rows[1].Remaining != "398800.00" {
		t.Fatal(rows)
	}
	for _, invalid := range [][]familyOrder{{next}, {q, third}, {q, next, q}} {
		a.call("POST", "mandates/family", bulkBody(t, map[string]any{"orders": invalid}), 400)
	}
	tick := q
	tick.Price = "4000.1"
	if r := check(tick)[0]; !strings.Contains(r.Reason, "价位") {
		t.Fatal(r)
	}
	if _, err = f.db.Exec(t.Context(), `UPDATE manager_fund_balances SET equity=CASE account_id WHEN '931003' THEN 500000 ELSE 0 END WHERE account_id IN ('931001','931003')`); err != nil {
		t.Fatal(err)
	}
	smallB := small
	smallB.Account = z.Account
	rows = check(q, smallB, smallB)
	if rows[1].Token != "2" || rows[1].Remaining != "139280.00" || rows[1].FamilyRemaining != "538080.00" || !strings.Contains(rows[2].Reason, "额度不足") {
		t.Fatal(rows)
	}
	if _, err = f.db.Exec(t.Context(), `UPDATE manager_fund_balances SET equity=0 WHERE account_id='931003'`); err != nil {
		t.Fatal(err)
	}
	if _, err = f.db.Exec(t.Context(), `UPDATE manager_fund_balances SET equity=-500000 WHERE account_id='931001'`); err != nil {
		t.Fatal(err)
	}
	if r := check(q)[0]; !strings.Contains(r.Reason, "合计") {
		t.Fatal(r)
	}
	a.call("PUT", "accounts/931002/bindings", `{"version":4,"traders":[],"funds":[],"counters":[],"reason":"撤权"}`, 200)
	if r := check(q)[0]; !strings.Contains(r.Reason, "未绑定") {
		t.Fatal(r)
	}
}

func TestFamilyVerifyIsAtomic(t *testing.T) {
	const receipt = "1 1 11 3 4 5 0 1 90 190 0 0 1 0 0 0 0 0 0 0 0"
	for _, line := range []string{receipt, "", "2" + receipt[1:], receipt + " 1", strings.Replace(receipt, "11", "12", 1), strings.Replace(receipt, "90", "91", 1), strings.Replace(receipt, "1 0", "1 9", 1)} {
		rows := []familyDecision{{Account: "000001", Grant: "11", Revision: 3, CounterVersion: 4, FundVersion: 5, available: 100, total: 200, margin: 10}}
		err := verifyFamily([]familyOrder{{Lots: 1, Batch: 1}}, rows, strings.NewReader(line))
		if (err == nil) != (line == receipt) {
			t.Fatal(line, err)
		}
	}
}

func TestFamilyCounterScope(t *testing.T) {
	f, q := familyFixture(t)
	a, b := &f.admin, &f.reviewer
	a.call("POST", "counter-accounts", strings.NewReplacer("CN01", "hk001", "CTP", "TAP", "000123", "000456", "USER01", "USER02").Replace(gatewayDraft), 200)
	verify := func(allowed bool) {
		t.Helper()
		check := a.call("POST", "mandates/check", bulkBody(t, q.mandateProbe), 200).Body.String()
		result := a.call("POST", "mandates/family", bulkBody(t, map[string]any{"orders": []familyOrder{q}}), 200).Body.String()
		if !strings.Contains(check, fmt.Sprintf(`"allowed":%t`, allowed)) || (!allowed && (!strings.Contains(check, "柜台账户未授权") || !strings.Contains(result, "柜台账户未授权"))) || (allowed && !strings.Contains(result, `"counter":"CN01"`)) {
			t.Fatalf("trial=%s admission=%s", check, result)
		}
	}
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	for i, list := range []string{`["hk001"]`, `["hk001","CN01"]`} {
		ids := submitMandates(t, *a, `["931002"]`, tradeDay, "", `"policy":{"restrictCounters":true,"counters":`+list+","+mandateFixturePolicy[1:], 200)
		verify(i == 0)
		b.call("POST", "mandates/"+ids[0]+"/review", mandateApprove, 200)
		if err := receivePermissions(t.Context(), f.db); err != nil {
			t.Fatal(err)
		}
		verify(i == 1)
	}
}
