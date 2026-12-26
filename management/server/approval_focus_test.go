package main

import (
	"encoding/json"
	"testing"
)

type approvalFocusList struct {
	Items        []struct{ ID string }
	Total        *int
	More, Active bool
}

func readApprovalFocus(t *testing.T, c *clientFixture, path string) approvalFocusList {
	t.Helper()
	var data approvalFocusList
	resp := c.call("GET", path, "", 200)
	if err := json.Unmarshal(resp.Body.Bytes(), &data); err != nil {
		t.Fatal(err)
	}
	return data
}

func checkApprovalFocus(t *testing.T, c *clientFixture, path, id string) {
	t.Helper()
	for _, bad := range []string{"-1", "1.5", "9223372036854775808", id + "&id=" + id} {
		c.call("GET", path+"&id="+bad, "", 400)
	}
	c.call("GET", path+"&id="+id+"&page=0", "", 400)
	data := readApprovalFocus(t, c, path+"&id="+id+"&size=1")
	if len(data.Items) != 1 || data.Items[0].ID != id || data.More || data.Total != nil && *data.Total != 1 {
		t.Fatalf("wrong %s focus %s: %+v", path, id, data)
	}
	page := readApprovalFocus(t, c, path+"&id="+id+"&size=1&page=2")
	if len(page.Items) != 0 || page.More || page.Total != nil && *page.Total != 1 {
		t.Fatalf("wrong %s second page: %+v", path, page)
	}
	missing := readApprovalFocus(t, c, path+"&id=9223372036854775807")
	if len(missing.Items) != 0 || missing.More || missing.Total != nil && *missing.Total != 0 || missing.Active != data.Active {
		t.Fatalf("wrong %s empty page or active flag: %+v", path, missing)
	}
	if items := readApprovalFocus(t, c, path).Items; len(items) == 0 {
		t.Fatalf("clearing id did not restore %s", path)
	}
}

func TestApprovalFocusLists(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	c.call("POST", "access/roles", `{"name":"业务查询","permissions":["accounts.read","rates.read","mandates.read","funds.read"],"reason":"个人范围查询"}`, 200)
	c.call("POST", "access/groups", `{"name":"业务查询组","role":"业务查询","accounts":["8001001"],"reason":"限单一账户"}`, 200)
	c.call("POST", "access/users", `{"username":"operator01","password":"`+accessPassword+`","enabled":true,"group":"业务查询组","reason":"个人范围查询"}`, 200)
	limited := clientFixture{t: t, r: c.r}
	signInOperator(&limited, accessPassword)
	first := submitRate(t, &c, []rateRule{sampleRate("margin", "account", "8001001", "15")}, 200)
	second := submitRate(t, &c, []rateRule{sampleRate("margin", "account", "8001002", "15")}, 200)
	checkApprovalFocus(t, &c, "rates?kind=margin", first)
	if items := readApprovalFocus(t, &c, "rates?kind=margin&size=1").Items; len(items) != 1 || items[0].ID != second {
		t.Fatal("newest batch missing on unfiltered first page")
	}
	checkApprovalFocus(t, &limited, "rates?kind=margin", first)
	batch := submitMandates(t, c, `["8001001","8001002"]`, tradeDay, "", `"policy":`+mandateFixturePolicy, 200)
	checkApprovalFocus(t, &c, "mandates?state=pending", batch[0])
	if _, err := db.Exec(t.Context(), `INSERT INTO manager_account_counters(account_id,counter,external) VALUES('8001002','LAB','EXT2')`); err != nil {
		t.Fatal(err)
	}
	in := statementBody(reconcileContext(t, &c, "8001002"))
	statementPreview(t, &c, &in)
	saved := c.call("POST", "reconcile", bulkBody(t, in), 200)
	var statement struct{ ID string }
	if err := json.Unmarshal(saved.Body.Bytes(), &statement); err != nil {
		t.Fatal(err)
	}
	checkApprovalFocus(t, &c, "reconcile?account=8001002", statement.ID)
	transfer := fundInput{ClientID: "transfer-001", Account: "8001001", Currency: "CNY", Amount: "200", Kind: "transfer", Peer: "8001002", Reason: "内部转账"}
	req := fundSend(&c, fundPreview(&c, transfer, "200.00"))
	checkApprovalFocus(t, &c, "funds/requests?account=8001001", req.ID)
	for _, path := range []string{"rates?id=" + second, "mandates?id=" + batch[1], "reconcile?id=" + statement.ID, "funds/requests?id=" + req.ID} {
		data := readApprovalFocus(t, &limited, path)
		if len(data.Items) > 0 || data.More || data.Total != nil && *data.Total != 0 {
			t.Fatalf("id query ignored scope: %s", path)
		}
	}
	snapshot, _ := riskRead(t, &c, riskTestScope, 200)
	warning := riskSubmit(t, &c, snapshot, riskAction{Kind: "warning"}, 200)
	checkApprovalFocus(t, &c, "risk/watch?target=8001001", warning)
	limited.call("GET", "risk/watch?target=8001001&id="+warning, "", 403)
}

func TestApprovalFocusRollover(t *testing.T) {
	_, c, _, s := rollFixture(t)
	c.call("POST", "rollover/plans", bulkBody(t, rollInput(s)), 200)
	overview := rollGet(t, &c, "SIMX")
	if !overview.Active || len(overview.Items) != 1 {
		t.Fatal("missing open plan")
	}
	checkApprovalFocus(t, &c, "rollover?market=SIMX", overview.Items[0].ID)
}
