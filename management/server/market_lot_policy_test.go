package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestMarketLotPolicy(t *testing.T) {
	f, q := familyFixture(t)
	a := &f.admin
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	a.call("POST", "access/roles", `{"name":"上限复核岗","permissions":["accounts.read","monitor.read","reference.read","review"],"reason":"复核"}`, 200)
	a.call("POST", "access/groups", `{"name":"上限复核组","role":"上限复核岗","allAccounts":true,"reason":"复核"}`, 200)
	a.call("POST", "access/users", `{"username":"lotcheck","enabled":true,"password":"Limits-Test123","group":"上限复核组","reason":"测试"}`, 200)
	b := clientFixture{t: t, r: a.r}
	b.firstLogin("lotcheck", "Limits-Test123")
	const path = "policy/market-lots"
	f.reviewer.call("GET", path, "", 403)
	const ok = `{"decision":"approved","reason":"核对上限"}`
	const reject = `{"decision":"rejected","reason":"草稿发生变化"}`
	submit := func(day string, draft int, source string, status int) string {
		t.Helper()
		w := a.call("POST", path, bulkBody(t, lotRequest{Market: "CFFEX", Day: day, Draft: draft, Source: source, Reason: "测试发布"}), status)
		if status != 200 {
			return ""
		}
		var out struct{ ID string }
		if json.Unmarshal(w.Body.Bytes(), &out) != nil || out.ID == "" {
			t.Fatal(w.Body)
		}
		return out.ID
	}
	review := func(id string, body string, status int) {
		t.Helper()
		b.call("POST", path+"/"+id+"/review", body, status)
	}
	check := func(lots int, version string, limit int, deny bool) {
		t.Helper()
		q.Lots = lots
		w := a.call("POST", "mandates/family", bulkBody(t, map[string]any{"orders": []familyOrder{q}}), 200)
		var out struct{ Orders []familyDecision }
		if json.Unmarshal(w.Body.Bytes(), &out) != nil || len(out.Orders) != 1 {
			t.Fatal(w.Body)
		}
		r := out.Orders[0]
		if deny != strings.Contains(r.Reason, "超过市场单笔手数上限") || !deny && r.Token == "" || deny && r.Token != "" {
			t.Fatal(w.Body)
		}
		if version == "" {
			if r.LotPolicy != nil {
				t.Fatal(r)
			}
			return
		}
		if r.LotPolicy == nil || r.LotPolicy.ID != version || r.LotPolicy.Lots != limit || r.LotPolicy.Market != "CFFEX" {
			t.Fatal(w.Body)
		}
	}
	save := func(day string, v int, value string) {
		refSave(a, "parameter", v, `{"market":"CFFEX","day":"`+day+`","setting":"maxLots","value":"`+value+`"}`, 200)
	}
	save(q.Day, 0, "2")
	check(5, "", 0, false)
	id := submit(q.Day, 1, "", 200)
	a.call("POST", path+"/"+id+"/review", ok, 403)
	submit(q.Day, 1, "", 409)
	check(5, "", 0, false)
	save(q.Day, 1, "3")
	review(id, ok, 409)
	review(id, reject, 200)
	req := readAudit(t, a, "action=复核市场单笔手数上限", 1)[0].RequestID
	w := a.call("GET", "audit/market-rule?requestId="+req, "", 200)
	var record struct{ ID, Setting, State, ReviewRequest, ActiveID string }
	if json.Unmarshal(w.Body.Bytes(), &record) != nil || record.ID != id || record.Setting != "maxLots" || record.State != "rejected" || record.ReviewRequest != req || record.ActiveID != "" {
		t.Fatal(w.Body)
	}
	id = submit(q.Day, 2, "", 200)
	if w := b.call("GET", "approvals?kind=lotPolicy", "", 200); !strings.Contains(w.Body.String(), "lotReview") {
		t.Fatal(w.Body)
	}
	review(id, ok, 200)
	review(id, ok, 409)
	check(4, id, 3, true)
	check(3, id, 3, false)
	save("2026-12-28", 0, "1")
	later := submit("2026-12-28", 1, "", 200)
	review(later, ok, 200)
	check(3, id, 3, false)
	submit(q.Day, 0, later, 409)
	rollback := submit(q.Day, 0, id, 200)
	check(4, id, 3, true)
	review(rollback, ok, 200)
	check(5, rollback, 0, false)
	if w := b.call("GET", path+"?id="+rollback, "", 200); !strings.Contains(w.Body.String(), "approved") {
		t.Fatal(w.Body)
	}
}

func TestMarketLotApplicantGrantChange(t *testing.T) {
	db, admin, _ := policyUsers(t)
	admin.call("POST", "access/roles", `{"name":"参数变更岗","permissions":["monitor.read","reference.read","system.write","accounts.read"],"reason":"申请"}`, 200)
	admin.call("POST", "access/groups", `{"name":"参数变更组","role":"参数变更岗","allAccounts":true,"reason":"申请"}`, 200)
	admin.call("POST", "access/users", `{"username":"limitmaker","password":"Example-Policy579","group":"参数变更组","enabled":true,"reason":"申请"}`, 200)
	user := clientFixture{t: t, r: admin.r}
	user.firstLogin("limitmaker", "Example-Policy579")
	const path = "policy/market-lots"
	w := user.call("POST", path, `{"market":"CFFEX","day":"2026-12-01","draft":1,"reason":"提交"}`, 200)
	var request struct{ ID string }
	if err := json.Unmarshal(w.Body.Bytes(), &request); err != nil || request.ID == "" {
		t.Fatal(w.Body)
	}
	// Exercise the approval transaction independently of UI role dependencies.
	if _, err := db.Exec(t.Context(), `UPDATE manager_roles SET permissions=array_remove(permissions,'reference.read') WHERE name='参数变更岗'`); err != nil {
		t.Fatal(err)
	}
	endpoint := path + "/" + request.ID + "/review"
	admin.call("POST", endpoint, `{"decision":"approved","reason":"核对申请人权限"}`, 403)
	admin.call("POST", endpoint, `{"decision":"rejected","reason":"权限已变化"}`, 200)
}
