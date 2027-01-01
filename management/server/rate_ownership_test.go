package main

import (
	"encoding/json"
	"fmt"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5"
)

func TestRateFamilyOwnership(t *testing.T) {
	f, q := familyFixture(t)
	ctx := t.Context()
	a, b := &f.admin, &f.reviewer
	if err := receivePermissions(ctx, f.db); err != nil {
		t.Fatal(err)
	}
	// Upgrade the old inline constraint with already approved rows present.
	if _, err := f.db.Exec(ctx, `ALTER TABLE manager_rate_rules DROP CONSTRAINT manager_rate_rules_scope_v14,
  ADD CONSTRAINT manager_rate_rules_scope_check CHECK (scope IN ('system','exchange','product','contract','group','account'))`); err != nil {
		t.Fatal(err)
	}
	for range 2 {
		if _, err := f.db.Exec(ctx, rateSchema); err != nil {
			t.Fatal(err)
		}
	}
	submitRate(t, a, []rateRule{sampleRate("margin", "master", "931002", "11")}, 400)
	submitRate(t, a, []rateRule{sampleRate("fee", "counter", "UNKNOWN", "1")}, 400)
	q.Lots, q.Filled = 1, 1
	check := func(scope, margin, fee, remaining string) {
		t.Helper()
		w := a.call("POST", "mandates/family", bulkBody(t, map[string]any{"orders": []familyOrder{q}}), 200)
		var result struct{ Orders []familyDecision }
		if json.Unmarshal(w.Body.Bytes(), &result) != nil || len(result.Orders) != 1 {
			t.Fatal(w.Body.String())
		}
		r := result.Orders[0]
		if r.Executed != 1 || r.Quote.Margin.Company == nil || r.Quote.Margin.Company.Rule.Scope != scope || r.FilledMargin != margin || r.FilledFee != fee || r.Remaining != remaining {
			t.Fatalf("scope %s: %+v", scope, r)
		}
	}
	propose := func(scope, target, pct string) string {
		return submitRate(t, a, []rateRule{sampleRate("margin", scope, target, pct), sampleRate("fee", scope, target, "0.02")}, 200)
	}
	approve := func(id string) {
		b.call("POST", "rates/"+id+"/review", `{"decision":"approved","reason":"核对费率归属"}`, 200)
	}
	first := propose("counter", "CN01", "12")
	check("system", "120000.00", "240.00", "879760.00")
	approve(first)
	check("counter", "144000.00", "360.00", "855640.00")
	load := func(old *rateSnapshot) rateSnapshot {
		t.Helper()
		var s rateSnapshot
		err := pgx.BeginFunc(ctx, f.db, func(tx pgx.Tx) error {
			var err error
			if old == nil {
				s, err = loadRateSnapshot(ctx, tx, q.Account, q.Contract, q.Day)
			} else {
				s, err = repriceSnapshot(ctx, tx, *old, q.Day)
			}
			return err
		})
		if err != nil {
			t.Fatal(err)
		}
		return s
	}
	original := load(nil)
	if original.Ownership == nil || original.Ownership.Master != "931001" || original.Ownership.Counter != "CN01" {
		t.Fatal("missing ownership")
	}
	card, err := newDailyCard(original, "4000", 2, 1, 100000000)
	if err != nil {
		t.Fatal(err)
	}
	if err = card.mark("4000", "1"); err != nil {
		t.Fatal(err)
	}
	if card.View.RiskMargin != "144000.00" || card.View.OpenFee != "360.00" {
		t.Fatal(card.View)
	}
	a.call("POST", "counter-accounts", strings.NewReplacer("CN01", "HK01", "CTP", "TAP", "000123", "000456", "USER01", "USER02").Replace(gatewayDraft), 200)
	a.call("PUT", "account-links/routes", fmt.Sprintf(`{"account":"931001","version":%d,"direct":false,"routes":[{"market":"CFFEX","counter":"HK01","version":1}],"reason":"迁移市场路由"}`, profileFor(a, "931001").Account.Version), 200)
	approve(propose("counter", "HK01", "19"))
	for _, tc := range []struct {
		s       rateSnapshot
		counter string
	}{{load(nil), "HK01"}, {load(&original), "CN01"}} {
		if tc.s.Ownership.Counter != tc.counter {
			t.Fatal(tc.s.Ownership)
		}
		n := 0
		for _, r := range tc.s.Rules {
			if r.Rule.Scope == "counter" {
				if r.Rule.Target != tc.counter {
					t.Fatal("mixed counter rules")
				}
				n++
			}
		}
		if n != 2 {
			t.Fatalf("counter %s: %d rules", tc.counter, n)
		}
	}
	current, err := newDailyCard(load(nil), "4000", 2, 1, 100000000)
	if err != nil || current.View.RiskMargin != "228000.00" {
		t.Fatal(err, current.View)
	}
	revised := sampleRate("margin", "counter", "CN01", "15")
	revised.Version = 1
	approve(submitRate(t, a, []rateRule{revised}, 200))
	err = pgx.BeginFunc(ctx, f.db, func(tx pgx.Tx) error {
		corrected, err := revisionStart(ctx, tx, revisionJob{revisionInput: revisionInput{Rates: true, Day: q.Day}}, card)
		if err != nil {
			return err
		}
		if corrected.View.RiskMargin != "180000.00" || corrected.View.OpenFee != "360.00" || corrected.Snapshot.Ownership.Counter != "CN01" || card.View.RiskMargin != "144000.00" {
			return fmt.Errorf("correction used wrong tariff: %+v", corrected.View)
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range submitMandates(t, *a, `["931002"]`, tradeDay, "", `"policy":`+mandateFixturePolicy, 200) {
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
	}
	if err := receivePermissions(ctx, f.db); err != nil {
		t.Fatal(err)
	}
	approve(propose("group", "自营交易", "13"))
	check("group", "156000.00", "360.00", "843640.00")
	approve(propose("master", "931001", "14"))
	check("master", "168000.00", "360.00", "831640.00")
	approve(propose("account", "931002", "1"))
	check("account", "120000.00", "360.00", "879640.00")
	pendingRule := sampleRate("fee", "master", "931001", "0.03")
	pendingRule.Version = 1
	pending := submitRate(t, a, []rateRule{pendingRule}, 200)
	a.call("PUT", "access/groups", `{"name":"独立复核","role":"资金复核","allAccounts":false,"accounts":["931002"],"groups":[],"version":1,"reason":"仅授权子账户"}`, 200)
	b.signInWith("operator01", accessPassword+"-changed")
	if resp := b.call("GET", "rates?state=pending", "", 200); !strings.Contains(resp.Body.String(), `"total":0`) {
		t.Fatal("restricted reviewer saw master scope")
	}
	b.call("POST", "rates/"+pending+"/review", `{"decision":"approved","reason":"不应通过"}`, 404)
	original.Ownership = nil
	if _, err := repriceSnapshot(ctx, nil, original, q.Day); err == nil {
		t.Fatal("legacy snapshot repriced using today's route")
	}
}
