package main

import (
	"encoding/json"
	"strings"
	"testing"
)

const gatewayDraft = `{"code":"CN01","vendor":"CTP","broker":"BROKER01","login":"USER01","external":"000123","name":"模拟一号","trade":"tcp://trade.example:1001","quote":"tcp://md.example:1002","credential":"demo-01","enabled":true,"version":0,"reason":"开立离线柜台"}`

func TestCounterTopology(t *testing.T) {
	s := adminAccounts(t)
	s.call("POST", "counter-accounts", strings.Replace(gatewayDraft, "trade.example", "user:password@host", 1), 400)
	s.call("POST", "counter-accounts", gatewayDraft, 200)
	s.call("POST", "counter-accounts", gatewayDraft, 409)
	s.call("POST", "counter-accounts", strings.NewReplacer("CN01", "HK01", "CTP", "TAP", "000123", "000456").Replace(gatewayDraft), 200)
	openProfile(&s, "917001", "自营交易", "主账户", "", 200)
	openProfile(&s, "917002", "自营交易", "子账户", "917001", 200)
	openProfile(&s, "917003", "自营交易", "主账户", "", 200)
	const route = `{"account":"917001","version":1,"direct":false,"routes":[{"market":"CFFEX","counter":"CN01","version":1},{"market":"SHFE","counter":"HK01","version":1}],"reason":"按市场选择柜台"}`
	s.call("PUT", "account-links/routes", strings.Replace(route, "SHFE", "CFFEX", 1), 400)
	s.call("PUT", "account-links/routes", strings.Replace(route, "917001", "917002", 1), 400)
	s.call("PUT", "account-links/routes", route, 200)
	s.call("PUT", "account-links/routes", route, 409)
	s.call("PUT", "account-links/routes", strings.Replace(route, "917001", "917003", 1), 200)
	s.call("POST", "counter-accounts", strings.NewReplacer(`"version":0`, `"version":1`, `"enabled":true`, `"enabled":false`).Replace(gatewayDraft), 400)
	for _, tc := range []struct{ id, market, counter string }{{"917001", "CFFEX", ""}, {"917002", "SHFE", "HK01"}, {"917002", "CFFEX", "CN01"}, {"917002", "DCE", ""}} {
		var r struct{ Counter, Denial string }
		b := s.call("GET", "account-links/resolve?account="+tc.id+"&market="+tc.market, "", 200)
		if json.Unmarshal(b.Body.Bytes(), &r) != nil || r.Counter != tc.counter || (r.Denial == "") != (tc.counter != "") {
			t.Fatal(b.Body.String())
		}
	}
	s.call("GET", "account-links", "", 200)
	s.call("GET", "account-links/family?account=917001", "", 200)
	v := clientFixture{t: t, r: s.r}
	v.signIn("viewer")
	v.call("GET", "account-links", "", 403)
	v.call("POST", "counter-accounts", gatewayDraft, 403)
}

func TestCounterBooks(t *testing.T) {
	s := adminAccounts(t)
	s.call("POST", "counter-accounts", gatewayDraft, 200)
	const route = `{"account":"917001","version":1,"direct":true,"routes":[{"market":"CFFEX","counter":"CN01","version":1}],"reason":"离线测试分账"}`
	for _, id := range []string{"917001", "917003"} {
		openProfile(&s, id, "自营交易", "主账户", "", 200)
		s.call("PUT", "account-links/routes", strings.Replace(route, "917001", id, 1), 200)
	}
	openProfile(&s, "917002", "自营交易", "子账户", "917001", 200)
	var v counterTemplate
	const path = "counter-accounts/statement"
	if err := json.Unmarshal(s.call("GET", path+"?code=CN01", "", 200).Body.Bytes(), &v); err != nil || v.Template == "" {
		t.Fatal(err, v.Template)
	}
	csv := strings.ReplaceAll(v.Template, ",,,,,,,,\n", ",0,0,0,0,0,0,0,0\n")
	facts := detailHeader + "\n" + `CN01,000123,2026-12-25,TOTAL,CFFEX,IF2701,持仓,-,多,5,3000
CN01,000123,2026-12-25,917002,CFFEX,IF2701,持仓,-,多,2,3000
CN01,000123,2026-12-25,917003,CFFEX,IF2701,持仓,-,多,3,3000
CN01,000123,2026-12-25,917002,CFFEX,IF2701,委托,O1,买,2,3000
CN01,000123,2026-12-25,917002,CFFEX,IF2701,成交,F1,买,2,3000`
	body := func(raw string) string {
		return bulkBody(t, map[string]any{"code": "CN01", "basis": v.Basis, "previous": v.Previous, "reason": "柜台账单", "csv": raw, "details": facts})
	}
	s.call("POST", path, body(strings.Replace(csv, ",0,0,0,0,0,0,0,0", ",1,1,0,0,0,0,1,0", 1)), 400)
	s.call("POST", path, strings.Replace(body(csv), "多,5", "多,6", 1), 400)
	s.call("POST", path, strings.Replace(body(csv), "917002,CFFEX", "999999,CFFEX", 1), 400)
	s.call("POST", path, body(csv), 200)
	var group struct {
		Positions []struct{ Quantity string }
		Missing   int
	}
	if err := json.Unmarshal(s.call("GET", "account-links/family?account=917001", "", 200).Body.Bytes(), &group); err != nil || len(group.Positions) != 1 || group.Positions[0].Quantity != "2" || group.Missing != 0 {
		t.Fatal(err, group)
	}
	s.call("POST", path, body(csv), 409)
	for _, id := range []string{"917001", "917002", "917003"} {
		b := reconcileContext(t, &s, id)
		if b.Split == nil || len(b.Statements) != 1 || b.Unavailable != "" {
			t.Fatalf("%+v", b)
		}
		input := statementBody(b)
		s.call("POST", "reconcile/preview", bulkBody(t, input), 400)
		input.Source = "split"
		input.CSV = ""
		if out := statementPreview(t, &s, &input); out.Issues != 0 {
			t.Fatal(out)
		}
		s.call("POST", "reconcile", bulkBody(t, input), 200)
	}
	s.call("PUT", "account-links/routes", strings.Replace(route, `"version":1`, `"version":2`, 1), 200)
	if b := reconcileContext(t, &s, "917003"); b.Unavailable == "" || b.Split != nil {
		t.Fatal("stale shared basis accepted")
	}
}
func TestVerifiedAccountLink(t *testing.T) {
	db := verifiedBusinessDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	s.call("POST", "account-groups", `{"name":"试验机构","kind":"机构","parent":"","version":0,"reason":"组织新增"}`, 200)
	refSave(&s, "currency", 0, `{"code":"CNY","name":"人民币","digits":"2","rounding":"half_up"}`, 200)
	for _, id := range []string{"914441", "914442"} {
		openProfile(&s, id, "试验机构", "主账户", "", 200)
	}
	const link = `{"account":"914441","original":"10","previous":"","run":"business","version":1,"reason":"核验交易编号"}`
	const path = "account-links/source"
	s.call("PUT", path, strings.Replace(link, "business", "other", 1), 400)
	s.call("PUT", path, link, 200)
	if !strings.Contains(s.call("GET", "accounts?portfolio=run&id=10", "", 200).Body.String(), "开户测试 · 914441") {
		t.Fatal("missing explicit account link")
	}
	s.call("PUT", path, strings.Replace(link, "914441", "914442", 1), 409)
	if !strings.Contains(s.call("GET", "account-links", "", 200).Body.String(), `"10"`) {
		t.Fatal("missing origin")
	}
	s.call("PUT", path, `{"account":"914441","original":"","previous":"10","run":"business","version":2,"reason":"解除关联"}`, 200)
	if s.list("id=914441").Summary.Equity != "0.00" {
		t.Fatal("identity must not create funds")
	}
}
func TestSplitBookSettlementEvidence(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	ctx := t.Context()
	openProfile(&c, "917111", "自营交易", "主账户", "", 200)
	c.call("POST", "counter-accounts", gatewayDraft, 200)
	c.call("POST", "counter-accounts", strings.NewReplacer("CN01", "HK01", "CTP", "TAP", "000123", "000456").Replace(gatewayDraft), 200)
	c.call("PUT", "account-links/routes", `{"account":"917111","version":1,"direct":true,"routes":[{"market":"CFFEX","counter":"CN01","version":1},{"market":"SHFE","counter":"HK01","version":1}],"reason":"双柜台核对"}`, 200)
	_, err := db.Exec(ctx, "UPDATE manager_fund_balances SET balance=123.45,equity=123.45,version=version+1 WHERE account_id='917111'")
	if err != nil {
		t.Fatal(err)
	}
	load := func(code, amt string) {
		var v counterTemplate
		err := json.Unmarshal(c.call("GET", "counter-accounts/statement?code="+code, "", 200).Body.Bytes(), &v)
		if err != nil {
			t.Fatal(err)
		}
		csv := strings.ReplaceAll(v.Template, ",,,,,,,,\n", ","+amt+","+amt+",0,0,0,0,"+amt+",0\n")
		c.call("POST", "counter-accounts/statement", bulkBody(t, map[string]any{"csv": csv, "basis": v.Basis, "previous": v.Previous, "code": code, "reason": "两个柜台精确相加"}), 200)
	}
	load("CN01", "34.23")
	if reconcileContext(t, &c, "917111").Unavailable == "" {
		t.Fatal("missing statement")
	}
	load("HK01", "89.22")
	b := reconcileContext(t, &c, "917111")
	if b.Split["CNY"]["equity"] != "123.45" {
		t.Fatal(b.Split)
	}
	in := reconcileInput{Account: b.Account, Source: "split", Reason: "柜台核对"}
	if sn := statementPreview(t, &c, &in); sn.Issues != 0 {
		t.Fatal(sn)
	}
	var rec struct{ ID string }
	if err := json.Unmarshal(c.call("POST", "reconcile", bulkBody(t, in), 200).Body.Bytes(), &rec); err != nil {
		t.Fatal(err)
	}
	c.call("POST", "access/roles", `{"name":"资金核验岗","permissions":["accounts.read","funds.read","review"],"reason":"测试"}`, 200)
	c.call("POST", "access/groups", `{"name":"资金核验组","role":"资金核验岗","accounts":["917111"],"reason":"测试"}`, 200)
	c.call("POST", "access/users", `{"username":"reconcilecheck","group":"资金核验组","password":"Reconcile-Test901","enabled":true,"reason":"测试"}`, 200)
	reviewer := clientFixture{t: t, r: c.r}
	reviewer.firstLogin("reconcilecheck", "Reconcile-Test901")
	const confirm = `{"decision":"confirm","reason":"复核确认","version":1}`
	c.call("POST", "reconcile/"+rec.ID+"/review", confirm, 403)
	reviewer.call("POST", "reconcile/"+rec.ID+"/review", confirm, 200)
	trial := func(ok bool) {
		tx, err := db.Begin(ctx)
		if err != nil {
			t.Fatal(err)
		}
		defer tx.Rollback(ctx)
		r := trialRun{members: []string{b.Account}}
		r.Day = b.Day
		if err := r.books(ctx, tx); err != nil {
			t.Fatal(err)
		}
		if len(r.Books) != 1 || (r.Books[0].Reconcile == "已核对") != ok {
			t.Fatal(r.Books)
		}
		t.Log(r.Books[0].Reconcile)
	}
	trial(true)
	load("CN01", "34.23")
	trial(false)
}
