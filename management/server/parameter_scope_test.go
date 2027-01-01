package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestParameterScope(t *testing.T) {
	db := testDB(t)
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	const role = `"name":"市场参数岗","permissions":["accounts.read","reference.read","monitor.read","system.write","review","settlement.read"],"reason":"参数管理"`
	a.call("POST", "access/roles", "{"+role+"}", 200)
	const group = `"name":"市场参数组","role":"市场参数岗","allAccounts":true,"reason":"市场分工"`
	a.call("POST", "access/groups", "{"+group+`,"parameterMarkets":["UNKNOWN"]}`, 400)
	a.call("POST", "access/groups", "{"+group+`,"parameterMarkets":["CFFEX"]}`, 200)
	a.call("PUT", "access/roles", `{"name":"市场参数岗","permissions":["audit.read"],"version":1,"reason":"验证"}`, 400)
	a.call("POST", "access/users", `{"username":"marketops","enabled":true,"group":"市场参数组","password":"`+accessPassword+`","reason":"测试"}`, 200)
	u := clientFixture{t: t, r: a.r}
	u.firstLogin("marketops", accessPassword)
	const fields = `{"market":"SHFE","setting":"maxLots","day":"2026-12-30","value":"8"}`
	refSave(&u, "parameter", 0, fields, 403)
	refSave(&a, "parameter", 0, fields, 200)
	const path = "policy/market-lots"
	const body = `{"market":"SHFE","day":"2026-12-30","draft":1,"reason":"上限"}`
	u.call("POST", path, body, 403)
	request := func(c *clientFixture, b string) string {
		w := c.call("POST", path, b, 200)
		var v struct{ ID string }
		if json.Unmarshal(w.Body.Bytes(), &v) != nil || v.ID == "" {
			t.Fatal(w.Body)
		}
		return path + "/" + v.ID + "/review"
	}
	outside := request(&a, body)
	const decision = `{"decision":"approved","reason":"核对"}`
	u.call("POST", outside, decision, 403)
	for _, q := range []string{"ops/parameter?market=SHFE", path, "approvals?kind=lotPolicy", "ops/settlement?day=2026-12-30"} {
		w := u.call("GET", q, "", 200)
		if strings.Contains(w.Body.String(), "SHFE") {
			t.Fatal(q, w.Body)
		}
	}
	refSave(&u, "parameter", 0, strings.Replace(fields, "SHFE", "CFFEX", 1), 200)
	own := request(&u, strings.Replace(body, "SHFE", "CFFEX", 1))
	// Old clients cannot clear a restriction by omitting the new field.
	a.call("PUT", "access/groups", "{"+group+`,"version":1}`, 200)
	u.call("GET", "me", "", 401)
	u.signInWith("marketops", accessPassword+"-changed")
	u.call("POST", outside, decision, 403)
	a.call("PUT", "access/groups", "{"+group+`,"version":2,"parameterMarkets":["SHFE"]}`, 200)
	a.call("POST", own, decision, 403)
	u.call("GET", "me", "", 401)
	u.signInWith("marketops", accessPassword+"-changed")
	u.call("POST", outside, decision, 200)
	a.call("POST", own, `{"decision":"rejected","reason":"范围调整"}`, 200)
	a.call("PUT", "access/groups", "{"+group+`,"version":3,"parameterMarkets":[]}`, 200)
	u.signInWith("marketops", accessPassword+"-changed")
	if !strings.Contains(u.call("GET", path, "", 200).Body.String(), "CFFEX") {
		t.Fatal("full scope not restored")
	}
}
