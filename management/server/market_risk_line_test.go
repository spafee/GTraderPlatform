package main

import (
	"encoding/json"
	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"strings"
	"testing"
)

func TestMarketRiskLines(t *testing.T) {
	f, _ := familyFixture(t)
	a := &f.admin
	a.call("POST", "access/roles", `{"name":"预警线复核岗","permissions":["accounts.read","monitor.read","reference.read","review"],"reason":"复核"}`, 200)
	a.call("POST", "access/groups", `{"name":"预警线组","role":"预警线复核岗","allAccounts":true,"reason":"复核"}`, 200)
	a.call("POST", "access/users", `{"username":"linecheck","enabled":true,"password":"Limits-Test123","group":"预警线组","reason":"复核"}`, 200)
	b := clientFixture{t: t, r: a.r}
	b.firstLogin("linecheck", "Limits-Test123")
	const path = "policy/market-risk"
	const approve = `{"decision":"approved","reason":"核对预警线"}`
	submit := func(market, day, value, source string) string {
		t.Helper()
		in := lotRequest{Market: market, Day: day, Source: source, Reason: "预警演练"}
		if source == "" {
			refSave(a, "parameter", 0, `{"market":"`+market+`","day":"`+day+`","setting":"riskAlert","value":"`+value+`"}`, 200)
			in.Draft = 1
		}
		w := a.call("POST", path, bulkBody(t, in), 200)
		var r struct{ ID string }
		if json.Unmarshal(w.Body.Bytes(), &r) != nil || r.ID == "" {
			t.Fatal(w.Body)
		}
		return r.ID
	}
	review := func(id string) { b.call("POST", path+"/"+id+"/review", approve, 200) }
	id := submit("CFFEX", tradeDay, "33.33333334", "")
	request := readAudit(t, a, "action=申请市场风险度预警线", 1)[0].RequestID
	const trace = "audit/market-rule?requestId="
	b.call("GET", trace+request, "", 403)
	a.call("GET", trace+"bad", "", 400)
	checkTrace := func(key, state, reviewID, active string) {
		t.Helper()
		w := a.call("GET", trace+key, "", 200)
		var r struct{ ID, Setting, State, Amount, Applicant, ApplyRequest, ReviewRequest, ActiveID string }
		if json.Unmarshal(w.Body.Bytes(), &r) != nil || r.ID != id || r.Setting != "riskAlert" || r.State != state || r.Amount != "33.33333334" || r.Applicant != "admin" || r.ApplyRequest != request || r.ReviewRequest != reviewID || r.ActiveID != active {
			t.Fatal(w.Body)
		}
	}
	checkTrace(request, "pending", "", "")
	denied := a.call("POST", path+"/"+id+"/review", approve, 403)
	a.call("GET", trace+denied.Header().Get("X-Request-ID"), "", 404)
	event := readAudit(t, a, "result=rejected&requestId="+denied.Header().Get("X-Request-ID"), 1)[0]
	if event.Action != "复核市场风险度预警线" || event.Target != "市场参数" {
		t.Fatal(event)
	}
	checkTrace(request, "pending", "", "")
	b.call("POST", "policy/market-lots/"+id+"/review", approve, 404)
	a.call("POST", "policy/market-lots", `{"market":"CFFEX","day":"2026-12-01","draft":1,"reason":"独立审批"}`, 200)
	if w := b.call("GET", "approvals?kind=riskLine", "", 200); !strings.Contains(w.Body.String(), "33.33333334") {
		t.Fatal(w.Body)
	}
	ctx := t.Context()
	const acct = "931002"
	p := fundPicture{digits: 2, currency: "CNY", usage: map[string]bookUsage{acct: {margin: 100}}, inventory: dayInventory{
		{market: "CFFEX", lots: 1, key: inventoryKey{account: acct}},
		{market: "CFFEX", lots: 1, key: inventoryKey{account: acct}},
		{market: "DCE", lots: 1, key: inventoryKey{account: acct}},
		{market: "SHFE", lots: 1, key: inventoryKey{account: "931003"}},
		{market: "SHFE", lots: 0, key: inventoryKey{account: acct}},
	}}
	if _, err := f.db.Exec(ctx, "UPDATE manager_fund_balances SET equity=3,margin=0 WHERE account_id='931002'"); err != nil {
		t.Fatal(err)
	}
	check := func(floating bool) []riskLine {
		t.Helper()
		row := gin.H{"account": acct, "remaining": "2.00"}
		if floating {
			row["floating"] = "0.00"
		}
		if err := pgx.BeginFunc(ctx, f.db, func(tx pgx.Tx) error { return p.valueAccounts(ctx, tx, []gin.H{row}) }); err != nil {
			t.Fatal(err)
		}
		if floating && row["riskPercent"] != "33.3333" {
			t.Fatal(row)
		}
		lines, _ := row["riskLines"].([]riskLine)
		return lines
	}
	if lines := check(true); len(lines) != 0 {
		t.Fatal(lines)
	}
	review(id)
	reviewed := readAudit(t, a, "action=复核市场风险度预警线", 1)[0].RequestID
	checkTrace(request, "approved", reviewed, id)
	checkTrace(reviewed, "approved", reviewed, id)
	review(submit("DCE", tradeDay, "33.33333333", ""))
	review(submit("SHFE", tradeDay, "10", ""))
	review(submit("CFFEX", "2026-12-28", "20", ""))
	if lines := check(true); len(lines) != 2 || lines[0].Version != id || lines[0].Reached || lines[1].Market != "DCE" || !lines[1].Reached {
		t.Fatal(lines)
	}
	if lines := check(false); len(lines) != 0 {
		t.Fatal(lines)
	}
	checkTrace(reviewed, "approved", reviewed, id)
	rolled := submit("CFFEX", tradeDay, "", id)
	review(rolled)
	checkTrace(request, "approved", reviewed, rolled)
	if lines := check(true); len(lines) != 1 || lines[0].Market != "DCE" {
		t.Fatal(lines)
	}
}

func TestMarketRiskUpgrade(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	_, err := db.Exec(ctx, `DROP TABLE manager_market_rules;
 CREATE TABLE manager_market_lot_policy(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,market text,day date,draft integer,base bigint,prior integer,lots integer,applicant text,reason text,submitted_at timestamptz,state text,reviewer text,note text,reviewed_at timestamptz,CHECK(lots<>prior),CHECK(draft=0 OR lots>0));
 CREATE UNIQUE INDEX manager_market_lot_pending ON manager_market_lot_policy(market) WHERE state='pending';
 CREATE INDEX manager_market_lot_active ON manager_market_lot_policy(market,day DESC,id DESC) WHERE state='approved';
 INSERT INTO manager_market_lot_policy(market,day,draft,base,prior,lots,state) VALUES('DCE','2026-12-25',1,0,0,4,'approved'),('DCE','2026-12-26',1,1,4,5,'pending');
 UPDATE manager_installation SET version=23`)
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 2; i++ {
		if err := initialize(ctx, db); err != nil {
			t.Fatal(err)
		}
	}
	var ok bool
	if err := db.QueryRow(ctx, `SELECT count(*)=2 AND sum(amount)=9 AND bool_and(setting='maxLots') AND max(id)=2 FROM manager_market_rules`).Scan(&ok); err != nil || !ok {
		t.Fatal(ok, err)
	}
}
