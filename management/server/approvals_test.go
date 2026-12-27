package main

import (
	"encoding/json"
	"testing"
)

func TestApprovalScopeAndState(t *testing.T) {
	admin, other := rateFixture(t)
	key := submitRate(t, &admin, []rateRule{sampleRate("margin", "account", "8001001", "15")}, 200)
	check := func(user *clientFixture, filter string, total int) {
		t.Helper()
		w := user.call("GET", "approvals?"+filter, "", 200)
		var data struct {
			Items []approvalRecord
			Total int
		}
		if err := json.Unmarshal(w.Body.Bytes(), &data); err != nil || data.Total != total || len(data.Items) != total {
			t.Fatal(filter, w.Body.String(), err)
		}
		if total == 1 && (data.Items[0].ID != key || data.Items[0].Kind != "rate" || data.Items[0].Path != "/rates" || data.Items[0].Query["id"] != key) {
			t.Fatal(data.Items)
		}
	}
	check(&admin, "view=mine", 1)
	check(&admin, "view=todo", 0)
	check(&other, "view=todo&q=8001001", 1)
	check(&other, "view=todo&kind=policy", 0)
	check(&other, "view=todo&kind=rate&q=8001002", 0)
	check(&other, "view=history", 0)
	admin.call("GET", "approvals?kind=not-a-kind", "", 400)
	other.call("POST", "rates/"+key+"/review", `{"decision":"approved","reason":"复核已核对"}`, 200)
	check(&other, "view=history", 1)
	check(&other, "view=todo", 0)
	check(&admin, "view=history&q=ratechecker", 1)
}

func TestApprovalRestrictedScope(t *testing.T) {
	admin, _ := rateFixture(t)
	admin.call("PUT", "access/groups", `{"name":"费率复核组","role":"费率复核","accounts":["8001001"],"version":1,"reason":"单户授权"}`, 200)
	other := clientFixture{t: t, r: admin.r}
	session := other.call("POST", "login", `{"username":"ratechecker","password":"`+testPassword("ratechecker")+"1"+`"}`, 200)
	other.cookie = session.Result().Cookies()[0]
	global := submitRate(t, &admin, []rateRule{sampleRate("margin", "exchange", "CFFEX", "12")}, 200)
	local := submitRate(t, &admin, []rateRule{sampleRate("margin", "account", "8001001", "15")}, 200)
	w := other.call("GET", "approvals?view=todo", "", 200)
	var r struct {
		Total int
		Items []approvalRecord
	}
	if err := json.Unmarshal(w.Body.Bytes(), &r); err != nil || r.Total != 1 || r.Items[0].ID != local {
		t.Fatal(w.Body.String())
	}
	other.call("POST", "rates/"+global+"/review", `{"decision":"rejected","reason":"授权核对"}`, 403)
}

func TestApprovalReleaseHistory(t *testing.T) {
	if !useOfflineFixture(t) {
		t.Skip("requires independent simulator")
	}
	s := adminAccounts(t)
	reviewer := releaseChecker(t, &s)
	w := s.call("POST", "platform/capture", bulkBody(t, map[string]string{"day": tradeDay, "reason": "申请定位演练"}), 200)
	var capture platformRecord
	if err := json.Unmarshal(w.Body.Bytes(), &capture); err != nil || capture.Evidence == nil {
		t.Fatal("missing proof", err)
	}
	request := releaseCommand{Day: tradeDay, Cutoff: capture.Evidence.Cutoff, Generation: capture.Evidence.Generation, Reason: "核对原始申请"}
	create := func() string {
		t.Helper()
		w := s.call("POST", "release/request", bulkBody(t, request), 200)
		var result struct{ ID string }
		if err := json.Unmarshal(w.Body.Bytes(), &result); err != nil || result.ID == "" {
			t.Fatal(w.Body.String(), err)
		}
		return result.ID
	}
	first := create()
	review := request
	review.ID = first
	review.Approve = new(bool)
	review.Reason = "补充依据后再申请"
	reviewer.call("POST", "release/review", bulkBody(t, review), 200)
	request.Reason = "第二次申请"
	second := create()
	for _, tc := range []struct{ query, expected, state string }{{"&id=" + first, first, "declined"}, {"&id=" + second, second, "pending"}, {"", second, "pending"}} {
		w = s.call("GET", "release?day="+tradeDay+tc.query, "", 200)
		var response struct{ Items []releaseItem }
		if err := json.Unmarshal(w.Body.Bytes(), &response); err != nil || len(response.Items) != 1 || response.Items[0].ID != tc.expected || response.Items[0].State != tc.state || response.Items[0].Confirmed != nil {
			t.Fatal(tc, w.Body.String(), err)
		}
	}
	s.call("GET", "release?id=invalid", "", 400)
	s.call("GET", "release/statement?day="+tradeDay+"&id="+first, "", 409)
}
