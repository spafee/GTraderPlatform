package main

import (
	"encoding/json"
	"strings"
	"testing"
)

const ledgerFixture = `
WITH requests AS(
 INSERT INTO manager_fund_requests(client_id,input_key,day,kind,account_id,currency,amount,peer_id,peer_currency,peer_amount,
 state,reason,applicant,reviewer,review_note,reviewed_at,plan)
 SELECT 'ledger-'||n,'fixture','2026-12-25',
 CASE WHEN n=33 THEN 'transfer' ELSE 'adjust' END,'8001001',CASE WHEN n=34 THEN 'USD' ELSE 'CNY' END,
 CASE WHEN n=33 THEN 75 ELSE 0.01 END,CASE WHEN n=33 THEN '8001003' ELSE '' END,CASE WHEN n=33 THEN 'CNY' ELSE '' END,
 CASE WHEN n=33 THEN 75 ELSE 0 END,'approved','=表格备注','ledger','reviewer','离线测试',now(),'{}'
 FROM generate_series(1,34) AS n RETURNING *)
 INSERT INTO manager_fund_ledger(request_id,day,kind,event,account_id,currency,peer_id,peer_currency,
 delta,held_delta,fee_delta,balance_before,balance_after,equity_before,equity_after,held_before,held_after,available_before,available_after,actor)
 SELECT id,day,kind,'post',account_id,currency,peer_id,peer_currency,
 CASE WHEN peer_id='' THEN amount ELSE -amount END,CASE WHEN peer_id='' THEN 0 ELSE -amount END,0,
 100,100+(CASE WHEN peer_id='' THEN amount ELSE -amount END),100,100+(CASE WHEN peer_id='' THEN amount ELSE -amount END),
 CASE WHEN peer_id='' THEN 0 ELSE amount END,0,CASE WHEN peer_id='' THEN 100 ELSE 100-amount END,
 100+(CASE WHEN peer_id='' THEN amount ELSE -amount END),'reviewer'
 FROM requests ORDER BY id
`

func TestLedgerIsolationAndCursor(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	if _, err := db.Exec(ctx, ledgerFixture); err != nil {
		t.Fatal(err)
	}
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	admin.call("POST", "access/roles", `{"name":"查看流水","permissions":["accounts.read","funds.read","funds.export"],"version":0,"reason":"资金审计"}`, 200)
	admin.call("POST", "access/groups", `{"name":"流水专岗","role":"查看流水","allAccounts":false,"groups":[],"accounts":["8001001"],"version":0,"reason":"单户范围"}`, 200)
	admin.call("POST", "access/users", `{"username":"operator01","password":"`+accessPassword+`","group":"流水专岗","enabled":true,"version":0,"reason":"单户范围"}`, 200)
	op := clientFixture{t: t, r: admin.r}
	signInOperator(&op, accessPassword)
	query := func(s clientFixture, suffix string) ledgerResponse {
		t.Helper()
		w := s.call("GET", "ledger?"+suffix, "", 200)
		var out ledgerResponse
		if err := json.Unmarshal(w.Body.Bytes(), &out); err != nil {
			t.Fatal(w.Body.String())
		}
		return out
	}
	all := query(admin, "by=group")
	if all.Total != 34 || len(all.Totals) != 2 || all.Totals[0].Net != "-74.68" || all.Totals[1].Currency != "USD" || all.Totals[1].Net != "0.01" {
		t.Fatalf("totals %+v", all.Totals)
	}
	first := query(op, "currency=CNY&by=kind")
	if first.Total != 32 || first.Next == "" || len(first.Items) != 30 || len(first.Breakdown) != 1 || first.Breakdown[0].Net != "0.32" {
		t.Fatalf("wrong count %d %+v", first.Total, first.Breakdown)
	}
	more := "currency=CNY&cursor=" + first.Next + "&revision=" + first.Revision
	last := query(op, more)
	if len(last.Items) != 2 || last.Next != "" || last.Items[0].ID == first.Next || last.Total != 32 {
		t.Fatal("cursor limits")
	}
	if query(op, "kind=transfer").Total != 0 {
		t.Fatal("counterparty escaped scope")
	}
	for _, key := range []string{"cursor=1", "from=2026-02-29", "currency=U", "event=unknown", "by=unknown", "kind=deposit&kind=withdraw", "request=-1"} {
		op.call("GET", "ledger?"+key, "", 400)
	}
	path := "ledger/export?currency=CNY&revision=" + first.Revision
	viewer := clientFixture{t: t, r: admin.r}
	viewer.signIn("viewer")
	viewer.call("GET", path, "", 403)
	op.call("GET", path+"&kind=adjust", "", 409) // The same rows under a different filter require their own revision.
	w := op.call("GET", path, "", 200)
	if strings.Count(w.Body.String(), "\r\n") != 33 || strings.Contains(w.Body.String(), "8001003") || !strings.Contains(w.Body.String(), "'=表格备注") {
		t.Fatal("bad CSV scope or escaping")
	}
	if _, err := db.Exec(ctx, "UPDATE manager_fund_ledger SET delta=delta"); err == nil {
		t.Fatal("mutable ledger")
	}
	if _, err := db.Exec(ctx, "UPDATE manager_accounts SET group_name='资产管理' WHERE id='8001001'"); err != nil {
		t.Fatal(err)
	}
	op.call("GET", path, "", 409)
	op.call("GET", "ledger?"+more, "", 409)
}
