package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestFamilyMasterScope(t *testing.T) {
	f, q := familyFixture(t)
	addSecondContract(t, &f)
	a, b := &f.admin, &f.reviewer
	receive := func() {
		t.Helper()
		if err := receivePermissions(t.Context(), f.db); err != nil {
			t.Fatal(err)
		}
	}
	receive()
	q.Cancel = true
	check := func(want string) familyDecision {
		t.Helper()
		w := a.call("POST", "mandates/family", bulkBody(t, map[string]any{"orders": []familyOrder{q}}), 200)
		var r struct{ Orders []familyDecision }
		if json.Unmarshal(w.Body.Bytes(), &r) != nil || len(r.Orders) != 1 {
			t.Fatal("decision missing")
		}
		d := r.Orders[0]
		if !strings.Contains(d.Reason, want) || want == "" && (d.Reason != "" || d.Token == "" || d.Cancelled != q.Lots) || want != "" && d.Token != "" {
			t.Fatal(want, d.Reason, d.Token, d.Cancelled)
		}
		return d
	}
	approve := func(body string) string {
		t.Helper()
		id := submitMandates(t, *a, `["931001"]`, tradeDay, "", body, 200)[0]
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
		return id
	}
	if check("").MasterScope != nil {
		t.Fatal("invented master limit")
	}
	restrict := `"policy":{"childScope":"restrict",` + mandateFixturePolicy[1:]
	submitMandates(t, *a, `["931002"]`, tradeDay, "", restrict, 400)
	submitMandates(t, *a, `["931001"]`, tradeDay, "", strings.Replace(restrict, "restrict", "invalid", 1), 400)
	approve(strings.ReplaceAll(restrict, "IF2701", "IF2702"))
	check("尚未核验接收回执")
	receive()
	check("超出主账户")
	deny := a.call("POST", "mandates/check", fundJSON(a, q.mandateProbe), 200)
	if !strings.Contains(deny.Body.String(), "超出主账户") {
		t.Fatal(deny.Body.String())
	}
	submitMandates(t, *a, `["931001"]`, tradeDay, "", `"policy":`+mandateFixturePolicy, 400)
	id := approve(strings.Replace(restrict, "IF2701", "*", 1))
	receive()
	accepted := check("")
	if accepted.MasterScope == nil || accepted.MasterScope.Grant != id || accepted.MasterScope.Mode != "restrict" || accepted.MasterScope.Receipt == "" {
		t.Fatal("master receipt")
	}
	proof := originalEvidence(q, accepted)
	q.Contract = "IF2702"
	check("合约未授权")
	q.Contract = "IF2701"
	approve(`"revokes":"` + id + `"`)
	receive()
	check("已失效")
	release := approve(strings.Replace(restrict, "restrict", "independent", 1))
	check("尚未核验接收回执")
	receive()
	d := check("")
	if d.MasterScope == nil || d.MasterScope.Grant != release || d.MasterScope.Mode != "independent" || proof.MasterScope.Grant != id {
		t.Fatal("changed admission proof")
	}
}
