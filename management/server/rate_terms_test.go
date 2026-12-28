package main

import (
	"encoding/json"
	"math/big"
	"strings"
	"testing"
)

// Check the same pricing policy across trial inputs and an immutable
// approved snapshot, including a company override below the exchange floor.
func TestRatePricingModes(t *testing.T) {
	in := trialRateInput("8001002", "IF2701", "2026-12-25", "100", "买开", 2)
	for _, c := range []struct {
		mode, factor, marginPercent, feeFixed        string
		margin, gross, net, income, discount, rebate string
	}{
		{"follow", "", "0", "0", "7200.00", "2.00", "2.00", "0.00", "0.00", "0.00"},
		{"add", "", "2", "3", "8400.00", "8.00", "6.32", "4.32", "0.60", "1.08"},
		{"multiple", "1.2", "0", "0", "8640.00", "2.40", "2.29", "0.29", "0.04", "0.07"},
		{"absolute", "", "14", "4", "8400.00", "8.00", "6.32", "4.32", "0.60", "1.08"},
		{"absolute", "", "10", "0.01", "7200.00", "2.00", "2.00", "0.00", "0.00", "0.00"},
	} {
		margin := sampleRate("margin", "account", in.Account, c.marginPercent)
		fee := sampleRate("fee", "account", in.Account, "0")
		margin.Pricing, margin.Factor = c.mode, c.factor
		fee.Pricing, fee.Factor, fee.Fixed = c.mode, c.factor, c.feeFixed
		if c.mode != "follow" {
			fee.Discount = "10"
			fee.Rebate = "20"
		}
		exchange := sampleRate("fee", "exchange", "CFFEX", "0")
		exchange.Fixed = "1"
		s := rateSnapshot{Account: in.Account, Contract: in.Contract, Day: in.Day, rateContract: rateContract{"CFFEX", "IF", "CNY", 300}, Digits: 2, Rounding: "half_up",
			Rules: []rateCandidate{{"1", sampleRate("margin", "exchange", "CFFEX", "12")}, {"1", exchange}, {"2", margin}, {"2", fee}}}
		out, err := s.quote(in)
		if err != nil {
			t.Fatal(c.mode, err)
		}
		f := out.Fee
		if out.Margin.Amount != c.margin || f.Amount != c.net || f.ExchangeCost != "2.00" || f.CompanyIncome != c.income || f.Company == nil || f.Company.Amount != c.income || f.DiscountAmount != c.discount || f.RebateAmount != c.rebate {
			t.Fatalf("%s margin %+v fee %+v", c.mode, out.Margin, f)
		}
		if sum := new(big.Rat).Add(rateNumber(f.Amount), rateNumber(f.RebateAmount)); sum.Add(sum, rateNumber(f.DiscountAmount)).Cmp(rateNumber(c.gross)) != 0 {
			t.Fatal("gross fee mismatch", c.mode)
		}
		perLot, err := s.marginPerLot(in)
		if err != nil || new(big.Rat).Mul(perLot, big.NewRat(2, 1)).Cmp(rateNumber(c.margin)) != 0 {
			t.Fatal("per-lot mismatch", perLot, err)
		}
	}
}

func TestRateEconomicsAndBounds(t *testing.T) {
	in := trialRateInput("8001002", "IF2701", "2026-12-25", "100", "买开", 3)
	floor := sampleRate("margin", "exchange", "CFFEX", "0")
	floor.Fixed = "0.0125"
	s := rateSnapshot{Account: in.Account, Contract: in.Contract, Day: in.Day, rateContract: rateContract{"CFFEX", "IF", "CNY", 300}, Digits: 2, Rounding: "half_up", Rules: []rateCandidate{{"1", floor}}}
	perLot, e := s.marginPerLot(in)
	result, err := s.quote(in)
	if e != nil || err != nil || perLot.Cmp(big.NewRat(1, 80)) != 0 || result.Margin.Amount != "0.04" {
		t.Fatalf("premature rounding %v %v %v", perLot, e, err)
	}
	mutated := in
	mutated.Account = "8001001"
	if _, err = s.quote(mutated); err == nil {
		t.Fatal("cross-account pricing")
	}
	fee := sampleRate("fee", "account", in.Account, "0")
	other := fee
	other.Pricing = "absolute"
	if rateIdentity(fee) != rateIdentity(other) {
		t.Fatal("pricing mode must revise the same version")
	}
	for _, a := range []func(*rateRule){
		func(r *rateRule) { r.Pricing = "unknown" },
		func(r *rateRule) { r.Pricing = "multiple"; r.Factor = "0.999" },
		func(r *rateRule) { r.Pricing = "multiple"; r.Factor = "1.1"; r.Fixed = "2" },
		func(r *rateRule) { r.Pricing = "multiple"; r.Factor = "1e1" },
		func(r *rateRule) { r.Pricing = "add"; r.Factor = "1.2" },
		func(r *rateRule) { r.Pricing = "follow"; r.Discount = "2" },
		func(r *rateRule) { r.Pricing = "follow"; r.Scope = "exchange" },
		func(r *rateRule) { r.Pricing = "add"; r.Scope = "exchange" },
		func(r *rateRule) { r.TierBasis = "month" },
		func(r *rateRule) { r.TierBasis = "week"; r.Tiers = []rateTier{{2, "1", "1"}} },
	} {
		r := fee
		a(&r)
		if r.validate() == nil {
			t.Fatal("accepted ambiguous or invalid rate", r)
		}
	}
	one, two := 1, 2
	in.PriorDayLots, in.PriorMonthLots = &two, &one
	if in.validate() == nil {
		t.Fatal("inconsistent cumulative quantities")
	}
	one = -1
	in.PriorDayLots = nil
	if in.validate() == nil {
		t.Fatal("negative volume")
	}
}

func TestRateSnapshotVersionsAndTiers(t *testing.T) {
	db := testDB(t)
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	checker := clientFixture{t: t, r: admin.r}
	// Use a reviewer with rates.read as well as review.
	admin.call("POST", "access/roles", `{"name":"定价复核","permissions":["accounts.read","rates.read","review"],"reason":"复核费率"}`, 200)
	admin.call("POST", "access/groups", `{"name":"定价复核组","role":"定价复核","allAccounts":true,"reason":"复核费率"}`, 200)
	admin.call("POST", "access/users", `{"username":"quotechecker","group":"定价复核组","enabled":true,"password":"`+testPassword("quotechecker")+`1","reason":"复核费率"}`, 200)
	session := checker.call("POST", "login", `{"username":"quotechecker","password":"`+testPassword("quotechecker")+`1"}`, 200)
	checker.cookie = session.Result().Cookies()[0]
	in := trialRateInput("8001002", "IF2701", "2026-12-25", "100", "买开", 1)
	snap := func() rateSnapshot {
		t.Helper()
		tx, err := db.Begin(t.Context())
		if err != nil {
			t.Fatal(err)
		}
		defer tx.Rollback(t.Context())
		s, err := loadRateSnapshot(t.Context(), tx, in.Account, in.Contract, in.Day)
		if err != nil {
			t.Fatal(err)
		}
		return s
	}
	approve := func(batch string) {
		t.Helper()
		checker.call("POST", "rates/"+batch+"/review", `{"decision":"approved","reason":"通过"}`, 200)
	}
	floor := sampleRate("fee", "exchange", "CFFEX", "0")
	floor.Fixed = "1"
	fee := sampleRate("fee", "account", in.Account, "0")
	fee.Fixed, fee.TierBasis = "4", "day"
	fee.Tiers = []rateTier{{3, "0", "2"}, {5, "0", "1"}}
	batch := submitRate(t, &admin, []rateRule{floor, fee}, 200)
	if len(snap().Rules) != 0 {
		t.Fatal("pending proposal was published")
	}
	approve(batch)
	s := snap()
	quote := func(s rateSnapshot) rateQuote {
		t.Helper()
		r, e := s.quote(in)
		if e != nil {
			t.Fatal(e)
		}
		return r.Fee
	}
	if q := quote(s); q.Amount != "" || q.Missing == "" {
		t.Fatal("missing day volume treated as zero", q)
	}
	n := 2
	in.PriorDayLots = &n
	if q := quote(s); q.Amount != "3.00" || q.Company.TierLots != 3 || q.Company.Tier != 3 {
		t.Fatal(q)
	}
	fee.TierBasis, fee.Version = "month", 1
	approve(submitRate(t, &admin, []rateRule{fee}, 200))
	later := snap()
	if q := quote(later); q.Amount != "" || q.Missing == "" {
		t.Fatal("missing month volume treated as zero", q)
	}
	m := 4
	in.PriorMonthLots = &m
	q := quote(later)
	q.Company.Rule.Tiers[1].Fixed = "999"
	if quote(later).Amount != "2.00" || quote(s).Amount != "3.00" {
		t.Fatal("mutable result changed a pinned quotation")
	}
	var api rateResult
	resp := admin.call("POST", "rates/trial", bulkBody(t, in), 200)
	if err := json.Unmarshal(resp.Body.Bytes(), &api); err != nil || api.Fee.Amount != quote(later).Amount {
		t.Fatal(err, resp.Body)
	}
	// Preserve the original snapshot while changing the basis for settlement.
	request := trialInput{Day: in.Day, Scope: "account", Target: in.Account, Kind: "trial"}
	_, missing := trialBody(&admin, request)
	if missing.Summary.Fee != "" || !strings.Contains(missing.Fills[0].FeeSource, "月初") {
		t.Fatal(missing.Summary, missing.Fills)
	}
	_, err := db.Exec(t.Context(), `INSERT INTO manager_ops_calendar(market,day,state,daytype,note)
	SELECT 'CFFEX', DATE '2026-12-01'+i,'closed','holiday','完整演练日历'
	FROM generate_series(0,22) i ON CONFLICT DO NOTHING;
	UPDATE manager_trade_cuts SET complete=true WHERE day='2026-12-24' AND account_id='8001002'`)
	if err != nil {
		t.Fatal(err)
	}
	_, full := trialBody(&admin, request)
	// Four lots on Dec 24 put every Dec 25 fill at the five-lot bracket.
	if full.Summary.Fee != "8.00" || !strings.Contains(full.Fills[0].FeeSource, "本月累计 6 手") {
		t.Fatalf("monthly pricing %+v %+v", full.Summary, full.Fills)
	}
	fee.TierBasis, fee.Version = "day", 2
	approve(submitRate(t, &admin, []rateRule{fee}, 200))
	_, daily := trialBody(&admin, request)
	if daily.Summary.Fee != "16.00" || daily.Fills[0].Fee != "10.00" || daily.Fills[1].Fee != "3.00" || daily.Fills[2].Fee != "3.00" {
		t.Fatal("whole-fill day tier", daily.Summary, daily.Fills)
	}
}
