package main

import (
	"encoding/json"
	"testing"
)

func TestFundTwoStage(t *testing.T) {
	f := fundSetup(t)
	a, r := &f.admin, &f.reviewer
	a.call("POST", "access/roles", `{"name":"冲突岗","permissions":["accounts.read","funds.read","funds.submit","funds.write"],"reason":"验证"}`, 400)
	a.call("POST", "access/roles", `{"name":"错误终审","permissions":["accounts.read","funds.read","funds.final"],"reason":"验证"}`, 400)
	a.call("POST", "access/roles", `{"name":"资金经办","permissions":["accounts.read","funds.read","funds.submit"],"reason":"验证"}`, 200)
	a.call("POST", "access/groups", `{"name":"资金经办组","role":"资金经办","allAccounts":true,"reason":"验证"}`, 200)
	a.call("POST", "access/users", `{"username":"fundmaker","enabled":true,"group":"资金经办组","password":"`+accessPassword+`","reason":"验证"}`, 200)
	maker := clientFixture{t: t, r: a.r}
	maker.firstLogin("fundmaker", accessPassword)
	send := func(key string) fundRequest {
		in := fundInput{ClientID: key, Account: "8001001", Currency: "CNY", Amount: "200", Kind: "transfer", Peer: "8001002", Reason: "分级转账"}
		return fundSend(&maker, fundPreview(&maker, in, "200.00"))
	}
	review := func(p *clientFixture, q fundRequest, stage, decision string, status int) {
		p.call("POST", "funds/requests/"+q.ID+"/review", `{"decision":"`+decision+`","stage":"`+stage+`","reason":"核对金额"}`, status)
	}
	todo := func(p *clientFixture, want int) {
		w := p.call("GET", "approvals?kind=fund&view=todo", "", 200)
		var result struct{ Total int }
		if json.Unmarshal(w.Body.Bytes(), &result) != nil || result.Total != want {
			t.Fatal(w.Body)
		}
	}
	before := fundBooks(a, "8001001", "CNY", 1)[0]
	q := send("two-stage-001")
	todo(r, 1)
	review(a, q, "", "approve", 409)
	review(a, q, "final", "approve", 409)
	review(a, q, "first", "approve", 400)
	review(r, q, "first", "approve", 200)
	review(r, q, "first", "approve", 200)
	review(r, q, "final", "approve", 403)
	review(a, q, "first", "approve", 409)
	todo(r, 0)
	todo(a, 1)
	held := fundBooks(a, "8001001", "CNY", 1)[0]
	if held.Held != "200.00" || held.Equity != before.Equity {
		t.Fatal(held)
	}
	review(a, q, "final", "approve", 200)
	review(a, q, "final", "approve", 200)
	todo(a, 0)
	posted := fundBooks(a, "8001001", "CNY", 1)[0]
	if posted.Equity == before.Equity || posted.Held != "0.00" {
		t.Fatal(posted)
	}
	// Even a full writer cannot reverse a two-stage posting with one signature.
	rev := fundSend(a, fundPreview(a, fundInput{ClientID: "two-stage-002", Kind: "reversal", OriginalID: q.ID, Reason: "冲正分级转账"}, "200.00"))
	review(r, rev, "", "approve", 409)
	a.call("POST", "access/roles", `{"name":"独立终审","permissions":["accounts.read","funds.read","review","funds.final"],"reason":"验证"}`, 200)
	a.call("POST", "access/groups", `{"name":"独立终审组","role":"独立终审","allAccounts":false,"accounts":["8001001"],"reason":"验证"}`, 200)
	a.call("POST", "access/users", `{"username":"fundfinal","enabled":true,"group":"独立终审组","password":"`+accessPassword+`","reason":"验证"}`, 200)
	final := clientFixture{t: t, r: a.r}
	final.firstLogin("fundfinal", accessPassword)
	todo(&final, 0)
	review(r, rev, "first", "approve", 400)
	a.call("PUT", "access/groups", `{"name":"独立终审组","role":"独立终审","allAccounts":false,"accounts":["8001001","8001002"],"version":1,"reason":"验证"}`, 200)
	final.signInWith("fundfinal", accessPassword+"-changed")
	review(r, rev, "first", "approve", 200)
	todo(&final, 1)
	review(&final, rev, "final", "reject", 200)
	todo(&final, 0)
	q = send("two-stage-003")
	review(r, q, "first", "approve", 200)
	if _, err := f.db.Exec(t.Context(), "UPDATE manager_users SET locked=true WHERE username='operator01'"); err != nil {
		t.Fatal(err)
	}
	review(a, q, "final", "approve", 409)
	review(a, q, "final", "reject", 200)
	after := fundBooks(a, "8001001", "CNY", 1)[0]
	if after.Equity != posted.Equity || after.Held != "0.00" {
		t.Fatal(after)
	}
}
