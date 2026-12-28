package main

import (
	"encoding/json"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"gtrader/manager/internal/marketwire"
)

func dailyReviewer(t *testing.T, a *clientFixture) clientFixture {
	t.Helper()
	a.call("POST", "access/roles", `{"name":"独立账簿复核","permissions":["accounts.read","funds.read","trades.read","settlement.read","rates.read","review"],"reason":"每日结转"}`, 200)
	a.call("POST", "access/groups", `{"name":"账簿复核组","allAccounts":true,"role":"独立账簿复核","reason":"结算演练"}`, 200)
	a.call("POST", "access/users", `{"username":"releasecheck","enabled":true,"password":"Release-Test1234","group":"账簿复核组","reason":"独立复核"}`, 200)
	checker := clientFixture{t: t, r: a.r}
	w := checker.call("POST", "login", `{"username":"releasecheck","password":"Release-Test1234"}`, 200)
	checker.cookie = w.Result().Cookies()[0]
	return checker
}
func approveDaily(t *testing.T, a, b *clientFixture, rules []rateRule) {
	t.Helper()
	id := submitRate(t, a, rules, 200)
	b.call("POST", "rates/"+id+"/review", rollApprove, 200)
}
func seedDaily(t *testing.T, db *pgxpool.Pool, a, b *clientFixture) {
	t.Helper()
	_, err := db.Exec(t.Context(), `
 INSERT INTO manager_ops_exchange(code,name,timezone)VALUES('SIMX','隔离测试','America/New_York');
 INSERT INTO manager_ops_product(code,market,name,currency)VALUES('SIMF','SIMX','模拟合约','CNY');
 INSERT INTO manager_ops_contract(code,product,expires,multiplier,tick)VALUES('SIM2702','SIMF','2027-02-15',100,0.01);
 INSERT INTO manager_ops_price(contract,day,prevclose,prevsettle,settlement)
 SELECT code,'2026-12-24',99,99,100 FROM manager_ops_contract WHERE code IN ('AG2703','M2705','SIM2702');
 INSERT INTO manager_ops_price(contract,day,prevclose,prevsettle,settlement)
 SELECT code,'2026-12-25',100,100,98 FROM manager_ops_contract WHERE code IN ('AG2703','M2705','SIM2702');`)
	if err != nil {
		t.Fatal(err)
	}
	var rules []rateRule
	for _, m := range []string{"DCE", "SHFE", "SIMX"} {
		margin := sampleRate("margin", "exchange", m, "10")
		fee := sampleRate("fee", "exchange", m, "0")
		margin.Start, fee.Start, fee.Fixed = "2026-12-24", "2026-12-24", "1"
		rules = append(rules, margin, fee)
	}
	extra := sampleRate("fee", "account", "8001001", "0")
	extra.Start, extra.Fixed, extra.Discount, extra.Rebate = "2026-12-24", "3", "10", "20"
	margin := sampleRate("margin", "account", "8001001", "2")
	margin.Pricing = "add"
	rules = append(rules, extra, margin)
	approveDaily(t, a, b, rules)
}

func dailyPreview(t *testing.T, a *clientFixture, m, day string, b dailyBinding, status int) dailyRates {
	t.Helper()
	var rates dailyRates
	w := a.call("POST", "market-schedule/preview", bulkBody(t, map[string]any{"market": m, "day": day, "binding": b}), status)
	if status == 200 {
		if err := json.Unmarshal(w.Body.Bytes(), &rates); err != nil || rates.Current.Version == "" || rates.Next.Version == "" {
			t.Fatal("missing approved basis", err)
		}
	}
	return rates
}
func dailyBody(t *testing.T, a *clientFixture, m, day, scope, base string, enable bool, p dayPlan) string {
	t.Helper()
	args := map[string]any{"market": m, "day": day, "scope": scope, "plan": p, "base": base, "enabled": enable, "reason": "核对两日快照"}
	if enable {
		b := map[string]dailyBinding{"SHFE": {"8001001", "AG2703", "99"}, "DCE": {"8001003", "M2705", "99"}, "SIMX": {"8001002", "SIM2702", "99"}}[m]
		if day == "2026-12-25" {
			b.FillPrice = "100"
		}
		args["binding"] = b
		args["rates"] = dailyPreview(t, a, m, day, b, 200)
	}
	return bulkBody(t, args)
}
func TestDailyPricingApproval(t *testing.T) {
	db := testDB(t)
	a := clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	checker := dailyReviewer(t, &a)
	const m, d = "SHFE", "2026-12-24"
	in := dailyBinding{"8001001", "AG2703", "99"}
	dailyPreview(t, &a, "CFFEX", "2026-12-25", dailyBinding{"8001002", "IF2701", "4142.2"}, 409)
	seedDaily(t, db, &a, &checker)
	dailyPreview(t, &checker, m, d, in, 403)
	dailyPreview(t, &a, m, d, dailyBinding{"8001001", "M2705", "99"}, 409)
	dailyPreview(t, &a, m, d, dailyBinding{"8001001", "AG2703", "99.5"}, 409)
	dailyPreview(t, &a, m, d, dailyBinding{"8001012", "AG2703", "99"}, 409)
	for _, limits := range []string{"1,100,101,120", "10,100,90,120"} {
		if _, err := db.Exec(t.Context(), "INSERT INTO manager_ops_rule(contract,day,minlots,maxlots,lowerlimit,upperlimit) VALUES('AG2703','2026-12-25',"+limits+")"); err != nil {
			t.Fatal(err)
		}
		dailyPreview(t, &a, m, d, in, 409)
		if _, err := db.Exec(t.Context(), "DELETE FROM manager_ops_rule WHERE contract='AG2703'"); err != nil {
			t.Fatal(err)
		}
	}
	view := dailyPreview(t, &a, m, d, in, 200)
	if view.Current.RiskMargin != "148.50" || view.Current.SettlementMargin != "150.00" || view.Current.OpenFee != "3.16" || view.Next.RiskMargin != "180.00" || view.Next.Mark != "" {
		t.Fatalf("preview %+v", view)
	}
	manual := pointPlan{Mode: "manual"}
	p := dayPlan{manual, manual, manual, manual}
	body := dailyBody(t, &a, m, d, "daily", "", true, p)
	a.call("POST", "market-schedule/plans", strings.Replace(body, "148.50", "0.01", 1), 409)
	a.call("POST", "market-schedule/plans", body, 200)
	var snapshot scheduleSnapshot
	read := func() {
		w := a.call("GET", "market-schedule?market=SHFE", "", 200)
		if err := json.Unmarshal(w.Body.Bytes(), &snapshot); err != nil {
			t.Fatal(err)
		}
	}
	read()
	path := "market-schedule/plans/" + snapshot.Versions[0].ID + "/review"
	if _, e := db.Exec(t.Context(), `UPDATE manager_ops_price SET settlement=101,version=version+1 WHERE contract='AG2703' AND day='2026-12-24'`); e != nil {
		t.Fatal(e)
	}
	checker.call("POST", path, rollApprove, 409)
	checker.call("POST", path, `{"decision":"rejected","reason":"结算价已变"}`, 200)
	a.call("POST", "market-schedule/plans", dailyBody(t, &a, m, d, "daily", "", true, p), 200)
	read()
	checker.call("POST", "market-schedule/plans/"+snapshot.Versions[0].ID+"/review", rollApprove, 200)
	read()
	run := snapshot.Runs[0]
	if run.Rates == nil || run.Rates.Current.Mark != "101" {
		t.Fatal(run)
	}
	a.call("POST", "market-schedule/runs/"+run.ID+"/action", `{"action":"cutoff","reason":"登记"}`, 200)
	fee := sampleRate("fee", "account", "8001001", "0")
	fee.Start, fee.Version, fee.Fixed = "2026-12-24", 1, "4"
	approveDaily(t, &a, &checker, []rateRule{fee})
	for range 2 {
		err := pgx.BeginFunc(t.Context(), db, func(tx pgx.Tx) error {
			cmd, err := claimMarket(t.Context(), tx, m, time.Now(), true)
			if cmd.id != "" {
				t.Fatal("stale plan was dispatched")
			}
			return err
		})
		if err != nil {
			t.Fatal(err)
		}
		read()
		if snapshot.Runs[0].Steps["cutoff"] != "waiting" || !strings.Contains(snapshot.Runs[0].Detail, "已变化") {
			t.Fatal(snapshot.Runs[0])
		}
		a.call("POST", "market-schedule/runs/"+run.ID+"/action", `{"action":"cutoff","reason":"再次手工申请"}`, 200)
		read()
		if snapshot.Runs[0].Detail != "" || snapshot.Runs[0].Steps["cutoff"] != "queued" {
			t.Fatal("stale manual action", snapshot.Runs[0])
		}
	}

}
func TestDailyNoDoubleSettlement(t *testing.T) {
	exchange := sampleRate("fee", "exchange", "SHFE", "0")
	exchange.Fixed = "1"
	s := rateSnapshot{Account: "8001001", Contract: "AG2703", Day: "2026-12-25", rateContract: rateContract{"SHFE", "AG", "CNY", 15}, Digits: 2, Rounding: "half_up",
		Rules: []rateCandidate{{"1", sampleRate("margin", "exchange", "SHFE", "10")}, {"2", exchange}}}
	c, e := newDailyCard(s, "102", 1, 0, 1000000)
	if e != nil {
		t.Fatal(e)
	}
	if e = c.mark("105", "1"); e != nil {
		t.Fatal(e)
	}
	// Two lots carried at 100. Close one at 102, open two and close one.
	// Prior 1*5*15 + current 1*3*15 = 120. Realized = 30. Fee = 4.
	v := marketwire.Settlement{PriorLots: 2, PriorTicks: 100, Opened: 2, CloseToday: 1, CloseYesterday: 1, Lots: 4, Position: 2, Opening: 1000000, MarkTicks: 105, Margin: 31500, MarkPnL: 12000, ClosePnL: 3000, Fee: 400, Balance: 1014600, Available: 983100}
	bill, err := reconcileDaily(c, v)
	if err != nil || bill.Equity != "10146.00" || bill.Available != "9831.00" {
		t.Fatal(err, bill)
	}
	for i := range 6 {
		w := v
		switch i {
		case 0:
			w.PriorTicks--
		case 1:
			w.Fee++
		case 2:
			w.Opening++
		case 3:
			w.Margin++
		case 4:
			w.CloseToday++
		case 5:
			w.Position++
		}
		if _, err = reconcileDaily(c, w); err == nil {
			t.Fatal("accepted altered closing", i)
		}
	}
}

func TestDailyOvernightAndReserve(t *testing.T) {
	day := sampleRate("margin", "exchange", "SHFE", "10")
	day.Holding = "day"
	night := sampleRate("margin", "exchange", "SHFE", "20")
	night.Holding = "night"
	fee := sampleRate("fee", "exchange", "SHFE", "0")
	fee.Fixed = "1"
	overnight := fee
	overnight.Fixed, overnight.Holding, overnight.Action = "8", "night", "closeYesterday"
	s := rateSnapshot{Account: "8001001", Contract: "AG2703", Day: "2026-12-25", rateContract: rateContract{"SHFE", "AG", "CNY", 15}, Digits: 2, Rounding: "half_up",
		Rules: []rateCandidate{{"1", day}, {"2", night}, {"3", fee}, {"4", overnight}}}
	c, err := newDailyCard(s, "100", 1, 0, 1000000)
	if err != nil {
		t.Fatal(err)
	}
	if err = c.mark("101", "1"); err != nil {
		t.Fatal(err)
	}
	reserved, ok := c.Terms.Reservation()
	if !ok || reserved != 15800 || c.View.RiskMargin != "150.00" || c.View.SettlementMargin != "303.00" || c.View.CloseTodayFee != "1.00" || c.View.CloseYesterdayFee != "8.00" {
		t.Fatal(reserved, c.View)
	}
	a := marketwire.Settlement{Opening: 1000000, PriorLots: 2, PriorTicks: 100, Lots: 1, CloseYesterday: 1, Position: 1, MarkTicks: 101, Margin: 30300, MarkPnL: 1500, Fee: 800, Balance: 1000700, Available: 970400}
	bill, err := reconcileDaily(c, a)
	if err != nil || bill.ExchangeCost != "8.00" || bill.Available != "9704.00" {
		t.Fatal(bill, err)
	}
	s.Rules = []rateCandidate{{"1", day}, {"3", fee}}
	if _, err = newDailyCard(s, "100", 1, 0, 1000000); err == nil {
		t.Fatal("accepted missing overnight floor")
	}
}

func TestDailyRejectsUnsafeTerms(t *testing.T) {
	f := sampleRate("fee", "exchange", "SHFE", "0")
	f.Fixed = "1"
	s := rateSnapshot{Account: "8001001", Contract: "AG2703", Day: "2026-12-25", rateContract: rateContract{"SHFE", "AG", "CNY", 15}, Digits: 2, Rounding: "half_up",
		Rules: []rateCandidate{{"1", sampleRate("margin", "exchange", "SHFE", "10")}, {"2", f}}}
	c, err := newDailyCard(s, "100", 1, 0, 1000000)
	if err != nil {
		t.Fatal(err)
	}
	if err = c.mark("101", "1"); err != nil {
		t.Fatal(err)
	}
	s.Day = "2026-12-28"
	n, err := newDailyCard(s, "101", 1, 0, 1000000)
	if err != nil {
		t.Fatal(err)
	}
	key := marketwire.Key{Day: c.Terms.Day, Next: n.Terms.Day, Current: c.Terms, Following: n.Terms}
	if !key.HasTerms() {
		t.Fatal("valid terms refused")
	}
	for i := range 7 {
		k := key
		switch i {
		case 0:
			k.Current.Version = k.Following.Version
		case 1:
			k.Current.Account, k.Following.Account = "000000", "000000"
		case 2:
			k.Current.TickScale, k.Following.TickScale = 8, 8
		case 3:
			k.Current.CloseYesterday = "9223372036854775807"
		case 4:
			k.Current.FillTicks = 9223372036854775807
		case 5:
			k.Current.Multiplier, k.Following.Multiplier = 9000000000000, 9000000000000
		case 6:
			k.Following.FillTicks++
		}
		if k.HasTerms() {
			t.Fatal("unsafe terms accepted", i)
		}
	}
}
