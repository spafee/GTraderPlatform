package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func reconcileContext(t *testing.T, c *clientFixture, account string) reconcileView {
	t.Helper()
	resp := c.call("GET", "reconcile/context?account="+account, "", 200)
	var book reconcileView
	if err := json.Unmarshal(resp.Body.Bytes(), &book); err != nil {
		t.Fatal(err)
	}
	return book
}

func statementBody(v reconcileView) reconcileInput {
	cols := append([]string{"day", "cutoff", "counter", "external", "currency"}, reconcileFields...)
	lines := []string{strings.Join(cols, ",")}
	for _, b := range v.Items {
		values := []string{v.Day, v.Cutoff, v.Counter, v.External, b.Currency}
		for _, key := range reconcileFields {
			values = append(values, b.Fields[key])
		}
		lines = append(lines, strings.Join(values, ","))
	}
	return reconcileInput{Account: v.Account, Source: "csv", CSV: strings.Join(lines, "\n"), Reason: "模拟对账"}
}

func statementPreview(t *testing.T, c *clientFixture, in *reconcileInput) reconcileSnapshot {
	t.Helper()
	resp := c.call("POST", "reconcile/preview", bulkBody(t, in), 200)
	var data struct {
		Snapshot reconcileSnapshot
		Token    string
	}
	if err := json.Unmarshal(resp.Body.Bytes(), &data); err != nil || data.Token == "" {
		t.Fatalf("bad preview %v", err)
	}
	in.Token = data.Token
	return data.Snapshot
}

func TestReconcileQuotesAndCutoff(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	exec := func(sql string) {
		t.Helper()
		if _, err := db.Exec(t.Context(), sql); err != nil {
			t.Fatal(err)
		}
	}
	v := reconcileContext(t, &c, "8001001")
	if v.TotalFX != "-8.10" || v.TotalEquity != "2871152.14" || v.Items[1].BaseBalance != "7201.90" || v.Unavailable == "" || v.Cutoff != "2026-12-25T15:00:00+08:00" {
		t.Fatalf("unexpected book %+v", v)
	}
	c.call("POST", "reconcile/preview", bulkBody(t, statementBody(v)), 409)
	exec(`INSERT INTO manager_account_counters(account_id,counter,external) VALUES('8001001','DEMO','EXT1')`)
	v = reconcileContext(t, &c, "8001001")
	if v.Unavailable != "" || v.Counter != "DEMO" || v.External != "EXT1" {
		t.Fatal("missing unique binding")
	}
	input := statementBody(v)
	if out := statementPreview(t, &c, &input); out.Issues != 0 || len(out.Items) != 2 {
		t.Fatal("equal balances differ")
	}
	changed := input
	changed.CSV = strings.Replace(input.CSV, v.Cutoff, "2026-12-25T14:59:59+08:00", 1)
	c.call("POST", "reconcile/preview", bulkBody(t, changed), 409)
	changed.CSV = strings.Replace(input.CSV, "EXT1", "EXT2", 1)
	c.call("POST", "reconcile/preview", bulkBody(t, changed), 400)
	changed.CSV = strings.Replace(input.CSV, "1000.00", "1000.001", 1)
	c.call("POST", "reconcile/preview", bulkBody(t, changed), 400)
	changed.CSV = strings.Replace(input.CSV, "1000.00", "1000.01", 1)
	c.call("POST", "reconcile", bulkBody(t, changed), 409)
	exec(`UPDATE manager_ops_fx SET version=version+1 WHERE base='USD' AND basis='settlement' AND day='2026-12-25'`)
	c.call("POST", "reconcile", bulkBody(t, input), 409)
	exec(`DELETE FROM manager_ops_fx WHERE base='USD' AND basis='settlement' AND day='2026-12-24'`)
	v = reconcileContext(t, &c, "8001001")
	if v.TotalEquity == "" || v.TotalFX != "" || v.Items[1].FX != "" || v.Items[1].Prior != nil {
		t.Fatal("missing prior settlement rate became zero")
	}
	exec(`DELETE FROM manager_ops_fx WHERE base='USD' AND basis='settlement' AND day='2026-12-25'`)
	v = reconcileContext(t, &c, "8001001")
	if v.TotalEquity != "" || v.Items[1].BaseBalance != "" || v.Items[1].Rate != nil {
		t.Fatal("other rate bases must not substitute for a missing settlement rate")
	}
	exec(`INSERT INTO manager_account_counters(account_id,counter,external) VALUES('8001002','DEMO','EXT1')`)
	if v := reconcileContext(t, &c, "8001001"); v.Unavailable == "" || v.External != "" {
		t.Fatal("ambiguous counter assignments should not be compared")
	}
}

func TestReconcileIndependentReviewAndSnapshots(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	reviewer := clientFixture{t: t, r: c.r}
	c.call("POST", "access/roles", `{"name":"资金核验岗","permissions":["accounts.read","funds.read","review"],"reason":"测试"}`, 200)
	c.call("POST", "access/groups", `{"name":"资金核验组","role":"资金核验岗","accounts":["8001001"],"reason":"测试"}`, 200)
	c.call("POST", "access/users", `{"username":"reconcilecheck","group":"资金核验组","password":"Reconcile-Test901","enabled":true,"reason":"测试"}`, 200)
	w := reviewer.call("POST", "login", `{"username":"reconcilecheck","password":"Reconcile-Test901"}`, 200)
	reviewer.cookie = w.Result().Cookies()[0]
	reviewer.call("GET", "reconcile/context?account=8001002", "", 404)
	reviewer.call("POST", "reconcile/preview", "{}", 403)
	_, err := db.Exec(t.Context(), `INSERT INTO manager_account_counters(account_id,counter,external) VALUES('8001001','LAB','EXT1'),('8001002','LAB','EXT2')`)
	if err != nil {
		t.Fatal(err)
	}
	capture := func(in reconcileInput) string {
		t.Helper()
		statementPreview(t, &c, &in)
		resp := c.call("POST", "reconcile", bulkBody(t, in), 200)
		var result struct{ ID string }
		if err := json.Unmarshal(resp.Body.Bytes(), &result); err != nil || result.ID == "" {
			t.Fatal("no saved snapshot")
		}
		c.call("POST", "reconcile", bulkBody(t, in), 409)
		return "reconcile/" + result.ID
	}
	hidden := capture(statementBody(reconcileContext(t, &c, "8001002")))
	reviewer.call("GET", hidden, "", 404)
	reviewer.call("POST", hidden+"/review", `{"decision":"confirm","reason":"测试","version":1}`, 404)
	v := reconcileContext(t, &c, "8001001")
	exact := capture(statementBody(v))
	const confirm = `{"decision":"confirm","reason":"复核确认","version":1}`
	c.call("POST", exact+"/review", confirm, 403)
	reviewer.call("POST", exact+"/review", confirm, 200)
	reviewer.call("POST", exact+"/review", confirm, 409)
	if out := reviewer.call("GET", "reconcile?state=verified&day=2026-12-25", "", 200); !strings.Contains(out.Body.String(), `"total":1`) {
		t.Fatal(out.Body.String())
	}
	input := statementBody(v)
	input.Source = "manual"
	rows := strings.Split(input.CSV, "\n")
	input.CSV = strings.Join(rows[:2], "\n")
	input.CSV += "\n" + strings.Replace(rows[2], ",USD,", ",EUR,", 1)
	input.CSV = strings.Replace(input.CSV, v.Items[0].Fields["balance"], "1.23", 1)
	snap := statementPreview(t, &c, &input)
	if snap.Issues != 3 || snap.Items[0].Class != "difference" || snap.Items[1].Class != "missingInternal" || snap.Items[2].Class != "missingExternal" {
		t.Fatalf("wrong issue classification %+v", snap.Items)
	}
	path := capture(input)
	c.call("POST", path+"/review", confirm, 409)
	reviewer.call("POST", path+"/handle", `{"version":1,"reason":"越权"}`, 403)
	c.call("POST", path+"/handle", `{"version":1,"reason":"跟踪对账差异"}`, 200)
	reviewer.call("POST", path+"/review", `{"version":2,"decision":"return","reason":"补充依据"}`, 200)
	c.call("POST", path+"/handle", `{"version":3,"reason":"补充凭据关联"}`, 200)
	reviewer.call("POST", path+"/review", `{"version":4,"decision":"confirm","reason":"持续跟进"}`, 200)
	if _, err := db.Exec(t.Context(), `UPDATE manager_fund_balances SET balance=100,version=version+1 WHERE account_id='8001001' AND currency='USD'`); err != nil {
		t.Fatal(err)
	}
	detail := reviewer.call("GET", path, "", 200).Body.String()
	for _, key := range []string{`"state":"tracked"`, "跟踪对账差异", "补充凭据关联", "1000.00", "持续跟进"} {
		if !strings.Contains(detail, key) {
			t.Fatalf("missing %s from snapshot", key)
		}
	}
	if result := reviewer.call("GET", "reconcile", "", 200); !strings.Contains(result.Body.String(), `"total":2`) || strings.Contains(result.Body.String(), "8001002") {
		t.Fatal(result.Body.String())
	}
	readAudit(t, &c, "action=复核资金对账", 3)
}
