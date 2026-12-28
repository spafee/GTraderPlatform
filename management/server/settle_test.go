package main

import (
	"context"
	"encoding/csv"
	"encoding/json"
	"github.com/jackc/pgx/v5/pgxpool"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5"
)

func TestSettlementComputation(t *testing.T) {
	db := testDB(t)
	ctx := context.Background()
	test := func(id string) trialRun {
		t.Helper()
		tx, err := db.BeginTx(ctx, pgx.TxOptions{IsoLevel: pgx.RepeatableRead})
		if err != nil {
			t.Fatal(err)
		}
		defer tx.Rollback(ctx)
		run, _, err := calculateTrial(ctx, tx, principal{AllAccounts: true}, trialInput{Day: tradeDay, Target: id, Scope: "account", Kind: "trial"})
		if err != nil {
			t.Fatal(err)
		}
		return run
	}
	a := test("8001002")
	if a.Summary.PnL != "-167940.00" || a.Summary.Quantity != "4" || a.Summary.Fee != "" || a.Summary.Margin != "" || !a.Frozen {
		t.Fatalf("unexpected single-contract trial %+v %+v", a.Summary, a.Positions)
	}
	b := test("8001001")
	if b.Summary.PnL != "" || b.Summary.Quantity != "6" || b.Summary.Pending == 0 || b.Summary.Abnormal == 0 || b.Summary.Differences == 0 || len(b.Books) != 2 || b.Books[1].BaseEquity != "7201.90" {
		t.Fatalf("unexpected mixed trial %+v %+v", b.Summary, b.Books)
	}
}

func trialFixture(t *testing.T) (*pgxpool.Pool, clientFixture, clientFixture) {
	t.Helper()
	db := testDB(t)
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	admin.call("POST", "access/roles", `{"name":"试算复核","permissions":["accounts.read","funds.read","trades.read","settlement.read","review"],"reason":"独立复核"}`, 200)
	admin.call("POST", "access/groups", `{"name":"试算复核组","role":"试算复核","accounts":["8001002"],"groups":["自营交易"],"reason":"部分户"}`, 200)
	admin.call("POST", "access/users", `{"username":"operator01","password":"`+accessPassword+`","enabled":true,"group":"试算复核组","reason":"复核"}`, 200)
	reviewer := clientFixture{t: t, r: admin.r}
	signInOperator(&reviewer, accessPassword)
	return db, admin, reviewer
}
func trialBody(c *clientFixture, in trialInput) (string, trialStatement) {
	c.t.Helper()
	var out struct {
		Statement trialStatement
		Token     string
	}
	w := c.call("POST", "settlements/preview", bulkBody(c.t, in), 200)
	if err := json.Unmarshal(w.Body.Bytes(), &out); err != nil || out.Token == "" || out.Statement.Source != "simulation" || !out.Statement.Frozen ||
		out.Statement.Fills == nil || out.Statement.Positions == nil || out.Statement.Books == nil || out.Statement.Issues == nil || out.Statement.Checks == nil {
		c.t.Fatalf("bad trial or null arrays: %v", err)
	}
	return bulkBody(c.t, trialProposal{trialInput: in, Token: out.Token, Reason: "=2+2"}), out.Statement
}
func savedTrial(c *clientFixture, in trialInput) trialBatch {
	c.t.Helper()
	body, s := trialBody(c, in)
	w := c.call("POST", "settlements", body, 200)
	var b trialBatch
	if err := json.Unmarshal(w.Body.Bytes(), &b); err != nil || b.ID == "" || b.trialInput != in || b.State != "pending" || b.Summary != s.Summary || !b.Frozen {
		c.t.Fatalf("bad trial response %+v: %v", b, err)
	}
	return b
}

const approveTrial = `{"decision":"approve","reason":"仅复核归档试算"}`
const rejectTrial = `{"decision":"reject","reason":"需复查依据"}`

func TestSettlementLifecycle(t *testing.T) {
	db, admin, reviewer := trialFixture(t)
	ctx := context.Background()
	viewer := clientFixture{t: t, r: admin.r}
	viewer.signIn("viewer")
	in := trialInput{Day: tradeDay, Scope: "account", Target: "8001002", Kind: "trial"}
	body, _ := trialBody(&viewer, in)
	viewer.call("POST", "settlements", body, 403)
	reviewer.call("POST", "settlements", body, 403)
	b := savedTrial(&admin, in)
	path := "settlements/" + b.ID
	admin.call("POST", "settlements", body, 409)
	admin.call("POST", path+"/review", approveTrial, 403)
	viewer.call("POST", path+"/review", approveTrial, 403)
	reviewer.call("POST", path+"/review", approveTrial, 200)
	reviewer.call("POST", path+"/review", approveTrial, 409)
	viewer.call("GET", path+"/export", "", 403)
	reviewer.call("GET", path+"/export", "", 403)
	res := admin.call("GET", path+"/export", "", 200).Body.String()
	if !strings.HasPrefix(res, "\ufeff") || !strings.Contains(res, "'=2+2") || !strings.Contains(res, "-167940.00") {
		t.Fatal("CSV safety or money formatting")
	}
	if _, err := csv.NewReader(strings.NewReader(res)).ReadAll(); err != nil {
		t.Fatal(err)
	}
	correction := in
	correction.BaseID = b.ID
	correction.Kind = "correction"
	correction.Contract = "IF2701"
	for _, price := range []string{"4400.2", "3599.8", "4143.1", "0", "-45", "4143.200000000"} {
		correction.Price = price
		admin.call("POST", "settlements/preview", bulkBody(t, correction), 400)
	}
	correction.Price = "4143.200"
	change := savedTrial(&admin, correction)
	if change.Summary.PnL != "1020.00" || change.BaseID != b.ID || change.Price != "4143.200" {
		t.Fatalf("correction %+v", change)
	}
	reviewer.call("POST", "settlements/"+change.ID+"/review", approveTrial, 200)
	admin.call("POST", "settlements/preview", bulkBody(t, correction), 409)
	original := admin.call("GET", path, "", 200).Body.String()
	if !strings.Contains(original, `"pnl":"-167940.00"`) || !strings.Contains(original, `"state":"approved"`) {
		t.Fatal("original overwritten")
	}
	rerun := in
	rerun.Kind = "recalc"
	rerun.BaseID = change.ID
	next := savedTrial(&admin, rerun)
	if next.Summary.PnL != b.Summary.PnL {
		t.Fatal("hypothetical mark was published")
	}
	reviewer.call("POST", "settlements/"+next.ID+"/review", rejectTrial, 200)
	var list struct {
		Items []trialBatch
		Total int
	}
	q := "settlements?scope=account&day=2026-12-25&state=approved&size=1"
	if err := json.Unmarshal(reviewer.call("GET", q, "", 200).Body.Bytes(), &list); err != nil || list.Total != 2 || len(list.Items) != 1 || list.Items[0].ID != change.ID {
		t.Fatalf("filtered list %+v %v", list, err)
	}
	if !strings.Contains(reviewer.call("GET", q+"&page=4", "", 200).Body.String(), `"items":[]`) {
		t.Fatal("empty list must be []")
	}
	for _, table := range []string{"manager_settlement_trials", "manager_settlement_reviews"} {
		if _, err := db.Exec(ctx, "DELETE FROM "+table); err == nil {
			t.Fatal("archive deletable")
		}
	}
	var exportCount, requests, reviews int
	err := db.QueryRow(ctx, `SELECT count(*) FILTER(WHERE action='导出结算试算单'),count(*) FILTER(WHERE action='申请结算试算'),count(*) FILTER(WHERE action='复核结算试算') FROM manager_audit WHERE result='success'`).Scan(&exportCount, &requests, &reviews)
	if err != nil || exportCount != 1 || requests != 3 || reviews != 3 {
		t.Fatalf("audit %d %d %d %v", exportCount, requests, reviews, err)
	}
}

func TestSettlementConcurrentProposal(t *testing.T) {
	db, admin, _ := trialFixture(t)
	in := trialInput{Day: tradeDay, Scope: "account", Target: "8001001", Kind: "trial"}
	body, _ := trialBody(&admin, in)
	codes := make(chan int, 2)
	for range 2 {
		go func() {
			r := httptest.NewRequest("POST", "/api/settlements", strings.NewReader(body))
			r.Header.Set("X-GTrader-Request", "1")
			r.Header.Set("Content-Type", "application/json")
			r.AddCookie(admin.cookie)
			w := httptest.NewRecorder()
			admin.r.ServeHTTP(w, r)
			codes <- w.Code
		}()
	}
	a, b := <-codes, <-codes
	var n int
	if err := db.QueryRow(context.Background(), "SELECT count(*) FROM manager_settlement_trials").Scan(&n); err != nil || n != 1 || !(a == 200 && b == 409 || a == 409 && b == 200) {
		t.Fatalf("proposal race %d %d saved=%d %v", a, b, n, err)
	}
}

func TestSettlementBoundsAndVisibility(t *testing.T) {
	db, admin, reviewer := trialFixture(t)
	if body := reviewer.call("GET", "settlements/options", "", 200).Body.String(); !strings.Contains(body, `"markets":[]`) || !strings.Contains(body, `"exchanges":[]`) || !strings.Contains(body, `"groups":["自营交易"]`) {
		t.Fatalf("options %s", body)
	}
	if body := admin.call("GET", "settlements/options", "", 200).Body.String(); !strings.Contains(body, `"code":"CN"`) || !strings.Contains(body, `"code":"CFFEX"`) {
		t.Fatalf("missing options %s", body)
	}
	for _, in := range []trialInput{
		{Day: tradeDay, Scope: "system", Kind: "trial"},
		{Day: tradeDay, Scope: "market", Target: "CN", Kind: "trial"},
		{Day: tradeDay, Scope: "exchange", Target: "CFFEX", Kind: "trial"},
	} {
		reviewer.call("POST", "settlements/preview", bulkBody(t, in), 403)
		_, s := trialBody(&admin, in)
		if s.Summary.Accounts != 12 || s.Summary.Quantity != "46" || !s.Frozen || s.Summary.Pending != 1 {
			t.Fatalf("system-wide sample %+v", s.Summary)
		}
	}
	noTrade := trialInput{Day: tradeDay, Scope: "exchange", Target: "DCE", Kind: "trial"}
	_, empty := trialBody(&admin, noTrade)
	if len(empty.Fills) != 0 || len(empty.Positions) != 0 || empty.Summary.Quantity != "" {
		t.Fatalf("mixed markets %+v", empty.Summary)
	}
	history := trialInput{Day: "2026-12-24", Scope: "account", Target: "8001002", Kind: "trial"}
	_, old := trialBody(&reviewer, history)
	if len(old.Books) != 0 || len(old.Fills) != 3 || old.Summary.PnL != "" || old.Positions[0].Settlement != "" {
		t.Fatal("borrowed books or settlement mark from a different day")
	}
	noAccount := trialInput{Day: tradeDay, Scope: "account", Target: "8001003", Kind: "trial"}
	// Select a hidden member directly to keep the account test independent of ordering.
	if err := db.QueryRow(context.Background(), "SELECT id FROM manager_accounts WHERE group_name<>'自营交易' AND id<>'8001002' ORDER BY id LIMIT 1").Scan(&noAccount.Target); err != nil {
		t.Fatal(err)
	}
	hidden := savedTrial(&admin, noAccount)
	reviewer.call("POST", "settlements/preview", bulkBody(t, noAccount), 404)
	reviewer.call("GET", "settlements/"+hidden.ID, "", 404)
	reviewer.call("POST", "settlements/"+hidden.ID+"/review", approveTrial, 404)
	group := trialInput{Day: tradeDay, Scope: "group", Target: "自营交易", Kind: "trial"}
	approvedScope := savedTrial(&admin, group)
	reviewer.call("GET", "settlements/"+approvedScope.ID, "", 200)
	if _, err := db.Exec(context.Background(), "UPDATE manager_accounts SET group_name='量化策略',version=version+1 WHERE id='8001001'"); err != nil {
		t.Fatal(err)
	}
	reviewer.call("GET", "settlements/"+approvedScope.ID, "", 404)
	if body := reviewer.call("GET", "settlements", "", 200).Body.String(); !strings.Contains(body, `"total":0`) {
		t.Fatal("archived group member outside current access")
	}
}

func TestSettlementStaleSources(t *testing.T) {
	db, admin, reviewer := trialFixture(t)
	ctx := context.Background()
	exec := func(sql string) {
		t.Helper()
		if _, err := db.Exec(ctx, sql); err != nil {
			t.Fatal(err)
		}
	}
	in := trialInput{Day: tradeDay, Scope: "account", Target: "8001001", Kind: "trial"}
	body, fresh := trialBody(&admin, in)
	exec("UPDATE manager_ops_price SET version=version+1 WHERE contract='IF2701'")
	admin.call("POST", "settlements", body, 409)
	b := savedTrial(&admin, in)
	path := "settlements/" + b.ID
	exec("DELETE FROM manager_ops_fx WHERE base='USD' AND basis='settlement' AND day='2026-12-25'")
	reviewer.call("POST", path+"/review", approveTrial, 409)
	reviewer.call("POST", path+"/review", rejectTrial, 200)
	_, noFX := trialBody(&admin, in)
	if fresh.Books[1].BaseEquity != "7201.90" || noFX.Books[1].BaseEquity != "" || noFX.Books[1].FXRate != "" {
		t.Fatal("real-time, legacy or prior-day quote substituted for settlement")
	}
	if body := admin.call("GET", path, "", 200).Body.String(); !strings.Contains(body, "7201.90") {
		t.Fatal("historical trial mutated after reference edit")
	}
}
func TestSettlementUsesEffectiveRules(t *testing.T) {
	admin, checker := rateFixture(t)
	rules := []rateRule{sampleRate("margin", "exchange", "CFFEX", "12"), sampleRate("fee", "exchange", "CFFEX", "0.002")}
	id := submitRate(t, &admin, rules, 200)
	in := trialInput{Day: tradeDay, Scope: "account", Target: "8001002", Kind: "trial"}
	before, initial := trialBody(&admin, in)
	if initial.Summary.Fee != "" || initial.Summary.Margin != "" {
		t.Fatal("unapproved rules used")
	}
	checker.call("POST", "rates/"+id+"/review", `{"decision":"approved","reason":"核验费率依据"}`, 200)
	admin.call("POST", "settlements", before, 409)
	_, priced := trialBody(&admin, in)
	if priced.Summary.Margin != "576345.60" || priced.Summary.Fee != "99.42" || priced.Fills[0].FeeSource != "交易所批次 "+id {
		t.Fatalf("incorrect fees %+v %+v", priced.Summary, priced.Fills)
	}
	in.Target = "8001001"
	_, mixed := trialBody(&admin, in)
	for _, f := range mixed.Fills {
		if f.Status == "reversed" && (f.Quantity != "0" || f.Price != "" || f.Fee != "") {
			t.Fatal("reversal counted")
		}
		if f.Status == "corrected" && (f.Price != "6120.2" || f.RawPrice != "6120.0" || f.Fee != "48.96") {
			t.Fatalf("wrong corrected basis %+v", f)
		}
	}
}

func TestSettlementCurrentReconciliation(t *testing.T) {
	db, admin, reviewer := trialFixture(t)
	ctx := context.Background()
	exec := func(sql string) {
		t.Helper()
		if _, err := db.Exec(ctx, sql); err != nil {
			t.Fatal(err)
		}
	}
	exec("INSERT INTO manager_account_counters(account_id,counter,external) VALUES('8001001','DEMO','EXT1')")
	in := statementBody(reconcileContext(t, &admin, "8001001"))
	statementPreview(t, &admin, &in)
	var result struct{ ID string }
	if err := json.Unmarshal(admin.call("POST", "reconcile", bulkBody(t, in), 200).Body.Bytes(), &result); err != nil {
		t.Fatal(err)
	}
	test := trialInput{Day: tradeDay, Scope: "account", Target: "8001001", Kind: "trial"}
	_, pending := trialBody(&admin, test)
	if pending.Books[0].Reconcile == "已核对" {
		t.Fatal("premature reconciliation")
	}
	reviewer.call("POST", "reconcile/"+result.ID+"/review", `{"decision":"confirm","reason":"独立复核","version":1}`, 200)
	body, verified := trialBody(&admin, test)
	for _, b := range verified.Books {
		if b.Reconcile != "已核对" {
			t.Fatalf("current reconciled book %+v", b)
		}
	}
	exec("UPDATE manager_fund_balances SET updated_at=updated_at+interval '1 second',version=version+1 WHERE account_id='8001001' AND currency='CNY'")
	admin.call("POST", "settlements", body, 409)
	_, stale := trialBody(&admin, test)
	for _, b := range stale.Books {
		if b.Reconcile == "已核对" {
			t.Fatalf("reconciliation for old book cutoff reused %+v", b)
		}
	}
}
