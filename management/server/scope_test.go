package main

import (
	"encoding/csv"
	"encoding/json"
	"testing"
)

func TestScopeCoversAggregatesExportAndMoves(t *testing.T) {
	admin, user := accessFixture(t)
	signInOperator(&user, accessPassword)
	const rights = `{"name":"核对岗","permissions":["accounts.read","accounts.write","accounts.export","trades.read"],"version":1,"reason":"授权本组管理"}`
	user.call("GET", "accounts/export", "", 403)
	admin.call("PUT", "access/roles", rights, 200)
	user.signInWith("operator01", accessPassword+"-changed")
	page := user.list("size=1&sort=id&dir=asc")
	if page.Total != 4 || len(page.Items) != 1 || len(page.Groups) != 2 || page.Summary.Equity != "6552180.89" || page.AlertCount != 0 ||
		len(page.Trend) != 30 || page.Trend[29].Equity != page.Summary.Equity {
		t.Fatalf("scope mismatch %d %+v %+v", page.Total, page.Summary, page.Groups)
	}
	if out := user.list("id=8001009"); out.Total != 0 || len(out.Groups) != 0 || len(out.Trend) != 0 || out.AlertCount != 0 {
		t.Fatal("unauthorized exact drilldown")
	}
	user.call("GET", "trades?account=8001009", "", 404)
	user.call("GET", "trades?account=8001002", "", 200)
	user.call("GET", "ops/exchange", "", 403)
	user.call("GET", "ops/settlement?day=2026-12-25", "", 403)
	user.call("GET", "audit", "", 403)
	rows, err := csv.NewReader(user.call("GET", "accounts/export?sort=id&dir=asc&revision="+page.Revision, "", 200).Body).ReadAll()
	if err != nil || len(rows) != 5 || rows[1][1] != "8001001" || rows[2][1] != "8001002" || rows[3][1] != "8001005" || rows[4][1] != "8001010" {
		t.Fatalf("incorrect export %v, err %v", rows, err)
	}
	change := func(id, group string, status int) {
		t.Helper()
		input := accountInput{settings: admin.list("id=" + id).Items[0].settings, Reason: "调整分组"}
		input.Group = group
		input.Name += "甲"
		data, err := json.Marshal(input)
		if err != nil {
			t.Fatal(err)
		}
		user.call("PUT", "accounts/"+id, string(data), status)
	}
	change("8001009", "自营交易", 404)
	change("8001002", "自营交易", 403)
	change("8001001", "量化策略", 403)
	change("8001002", "量化策略", 200)
	user.call("GET", "accounts/export?revision="+page.Revision, "", 409)
	user.call("POST", "accounts", `{"id":"9000001","group":"量化策略","name":"范围外","status":"已冻结","marginRate":"14","openRate":"0","closeRate":"0","todayRate":"0","reason":"新增"}`, 403)
	if a := admin.list("id=8001009").Items[0]; a.Version != 1 || a.Group != "套利对冲" {
		t.Fatal("forbidden edit applied")
	}
}

func TestReinitializePreservesAccessAndAudit(t *testing.T) {
	db := testDB(t)
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	admin.call("POST", "access/roles", `{"name":"交接岗","permissions":["accounts.read"],"version":0,"reason":"重启保留"}`, 200)
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	var versions, entries int
	if err := db.QueryRow(t.Context(), `SELECT (SELECT count(*) FROM manager_roles WHERE name='交接岗' AND version=1),
    (SELECT count(*) FROM manager_audit WHERE reason='重启保留' AND request_id<>'' AND result='success')`).Scan(&versions, &entries); err != nil || versions != 1 || entries != 1 {
		t.Fatalf("restart overwrote records %v %d %d", err, versions, entries)
	}
}
