package main

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5/pgxpool"
)

type fundFixture struct {
	db       *pgxpool.Pool
	admin    clientFixture
	reviewer clientFixture
}

func fundSetup(t *testing.T) fundFixture {
	t.Helper()
	db := testDB(t)
	return fundOperators(t, db, testRouter(t, db))
}

func fundOperators(t *testing.T, db *pgxpool.Pool, r http.Handler) fundFixture {
	t.Helper()
	admin, review := clientFixture{t: t, r: r}, clientFixture{t: t, r: r}
	admin.signIn("admin")
	admin.call("POST", "access/roles", `{"name":"资金复核","permissions":["accounts.read","funds.read","review"],"reason":"独立复核"}`, 200)
	admin.call("POST", "access/groups", `{"name":"独立复核","role":"资金复核","allAccounts":true,"reason":"授权"}`, 200)
	admin.call("POST", "access/users", `{"username":"operator01","enabled":true,"group":"独立复核","password":"`+accessPassword+`","reason":"测试"}`, 200)
	signInOperator(&review, accessPassword)
	return fundFixture{db, admin, review}
}

func fundJSON(s *clientFixture, v any) string {
	s.t.Helper()
	b, err := json.Marshal(v)
	if err != nil {
		s.t.Fatal(err)
	}
	return string(b)
}

func fundPreview(s *clientFixture, in fundInput, hold string) fundInput {
	s.t.Helper()
	w := s.call("POST", "funds/preview", fundJSON(s, in), 200)
	var p struct {
		Request     fundRequest
		Hold, Token string
	}
	if err := json.Unmarshal(w.Body.Bytes(), &p); err != nil || p.Token == "" || p.Hold != hold || p.Request.Kind != in.Kind {
		s.t.Fatalf("bad preview %+v (%v)", p, err)
	}
	in.Token = p.Token
	return in
}

func fundSend(s *clientFixture, in fundInput) fundRequest {
	s.t.Helper()
	w := s.call("POST", "funds/requests", fundJSON(s, in), 200)
	var q fundRequest
	if err := json.Unmarshal(w.Body.Bytes(), &q); err != nil || q.ID == "" || q.Kind != in.Kind {
		s.t.Fatalf("invalid request %#v", q)
	}
	return q
}
func fundReview(s *clientFixture, id, decision string, code int) fundRequest {
	s.t.Helper()
	w := s.call("POST", "funds/requests/"+id+"/review", fmt.Sprintf(`{"decision":%q,"reason":"二人复核"}`, decision), code)
	var q fundRequest
	if code == 200 {
		if err := json.Unmarshal(w.Body.Bytes(), &q); err != nil || q.ID != id || q.Reviewer == "" || q.State == "pending" {
			s.t.Fatalf("invalid review %+v", q)
		}
	}
	return q
}
func fundBooks(s *clientFixture, id, currency string, count int) []fundBalance {
	s.t.Helper()
	w := s.call("GET", "funds/balances?account="+id+"&currency="+currency, "", 200)
	var page struct {
		Items []fundBalance
		Total int
	}
	if err := json.Unmarshal(w.Body.Bytes(), &page); err != nil || len(page.Items) != count || page.Total != count {
		s.t.Fatalf("unexpected books %+v: %v", page, err)
	}
	return page.Items
}
func TestFundTransferAndReversal(t *testing.T) {
	f := fundSetup(t)
	s, r := &f.admin, &f.reviewer
	before := s.list("id=8001001")
	in := fundInput{ClientID: "transfer-001", Account: "8001001", Currency: "CNY", Amount: "200", Kind: "transfer", Peer: "8001002", Reason: "内部转账"}
	r.call("POST", "funds/preview", fundJSON(r, in), 403)
	in = fundPreview(s, in, "200.00")
	req := fundSend(s, in)
	if replay := fundSend(s, in); replay.ID != req.ID {
		t.Fatal("idempotency failed")
	}
	changed := in
	changed.Amount = "210"
	s.call("POST", "funds/requests", fundJSON(s, changed), 409)
	held := s.list("id=8001001")
	if held.Summary.Held != "200.00" || held.Items[0].Available != "1925930.24" || held.Summary.Equity != before.Summary.Equity ||
		held.Summary.Available != held.Trend[len(held.Trend)-1].Available || held.Revision == before.Revision {
		t.Fatalf("wrong hold %+v", held.Summary)
	}
	s.call("GET", "accounts/export?revision="+before.Revision, "", 409)
	fundReview(s, req.ID, "approve", 403)
	posted := fundReview(r, req.ID, "approve", 200)
	if !posted.CanReverse {
		t.Fatal("approved request not reversible")
	}
	fundReview(r, req.ID, "approve", 200)
	fundReview(r, req.ID, "reject", 409)
	debit := fundBooks(s, "8001001", "CNY", 1)[0]
	credit := fundBooks(s, "8001002", "CNY", 1)[0]
	if debit.Held != "0.00" || debit.Balance != "2855190.01" || credit.Equity != "1982800.00" || debit.Equity != "2863750.24" {
		t.Fatalf("transfer crossed books %+v %+v", debit, credit)
	}
	mirror := fundInput{Kind: "reversal", OriginalID: req.ID, ClientID: "transfer-rev1", Reason: "冲正转账"}
	rev := fundSend(s, fundPreview(s, mirror, "200.00"))
	if rev.Account != "8001002" || rev.Peer != "8001001" || rev.Amount != "-200.00" {
		t.Fatalf("wrong direction %+v", rev)
	}
	mirror.ClientID = "transfer-rev2"
	s.call("POST", "funds/preview", fundJSON(s, mirror), 409)
	fundReview(r, rev.ID, "reject", 200)
	rev = fundSend(s, fundPreview(s, mirror, "200.00"))
	fundReview(r, rev.ID, "approve", 200)
	mirror.ClientID = "transfer-rev3"
	s.call("POST", "funds/preview", fundJSON(s, mirror), 409)
	mirror.OriginalID = rev.ID
	s.call("POST", "funds/preview", fundJSON(s, mirror), 409)
	if got := s.list("id=8001001").Summary; got.Equity != before.Summary.Equity || got.Available != before.Summary.Available {
		t.Fatalf("incomplete reversal: %+v", got)
	}
	var posts, holds, releases int
	err := f.db.QueryRow(t.Context(), `SELECT count(*) FILTER(WHERE event='post'),count(*) FILTER(WHERE event='hold'),
        count(*) FILTER(WHERE event='release') FROM manager_fund_ledger`).Scan(&posts, &holds, &releases)
	if err != nil || posts != 4 || holds != 3 || releases != 1 {
		t.Fatalf("events %d %d %d %v", posts, holds, releases, err)
	}
	for _, stmt := range []string{"DELETE FROM manager_fund_ledger", "UPDATE manager_fund_ledger SET delta=0", "TRUNCATE manager_fund_ledger"} {
		if _, err := f.db.Exec(t.Context(), stmt); err == nil {
			t.Fatal("immutable events changed")
		}
	}
	if err := initialize(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	if fundBooks(s, "8001001", "CNY", 1)[0].Version != 4 {
		t.Fatal("book version reset")
	}
}

func TestFundConcurrentSubmission(t *testing.T) {
	f := fundSetup(t)
	s := &f.admin
	entry := fundPreview(s, fundInput{Kind: "fee", Account: "8001002", Currency: "CNY", Amount: "5.50", Reason: "费用补扣", ClientID: "offline-fee-1"}, "5.50")
	body := fundJSON(s, entry)
	start := make(chan struct{})
	results := make(chan int, 2)
	for range 2 {
		go func() {
			req := httptest.NewRequest("POST", "/api/funds/requests", strings.NewReader(body))
			req.AddCookie(s.cookie)
			req.Header.Set("Content-Type", "application/json")
			req.Header.Set("X-GTrader-Request", "1")
			w := httptest.NewRecorder()
			<-start
			s.r.ServeHTTP(w, req)
			results <- w.Code
		}()
	}
	close(start)
	a, b := <-results, <-results
	if a != 200 || b != 200 {
		t.Fatalf("concurrent retry %d %d", a, b)
	}
	var count int
	if err := f.db.QueryRow(t.Context(), "SELECT count(*) FROM manager_fund_ledger").Scan(&count); err != nil || count != 1 {
		t.Fatal("duplicate holds")
	}
	q := fundSend(s, entry)
	fundReview(&f.reviewer, q.ID, "approve", 200)
	if got := s.list("id=8001002").Items[0]; got.Fee != "1361.80" || got.Equity != "1982594.50" || got.Held != "0.00" {
		t.Fatalf("unexpected fee %+v", got)
	}
	rev := fundSend(s, fundPreview(s, fundInput{Kind: "reversal", OriginalID: q.ID, ClientID: "offline-fee-2", Reason: "撤销补扣"}, "0"))
	fundReview(&f.reviewer, rev.ID, "approve", 200)
	if got := s.list("id=8001002").Items[0]; got.Fee != "1356.30" || got.Equity != "1982600.00" {
		t.Fatal("fee not reversed")
	}
}

func TestFundConversionAndRuleChanges(t *testing.T) {
	f := fundSetup(t)
	s, r := &f.admin, &f.reviewer
	currencies := s.call("GET", "funds/currencies?q=USD", "", 200)
	if !strings.Contains(currencies.Body.String(), `"digits":2`) {
		t.Fatal("missing usable currency")
	}
	in := fundInput{Kind: "convert", Account: "8001001", Currency: "USD", PeerCurrency: "CNY", Amount: "100.01", Reason: "结算换汇", ClientID: "convert-01"}
	before := fundBooks(s, "8001001", "CNY", 1)[0]
	if before.PrevEquity == nil || *before.PrevEquity != "2825390.01" || before.Balance != "2855390.01" || *before.Unrealized != "8560.23" {
		t.Fatalf("unexpected opening snapshot %+v", before)
	}
	for _, target := range []string{"USD", "JPY", "XXX"} {
		copy := in
		copy.PeerCurrency = target
		s.call("POST", "funds/preview", fundJSON(s, copy), 400)
	}
	q := fundSend(s, fundPreview(s, in, "100.01"))
	if q.PeerAmount != "720.26" || q.FXRate != "7.20190000" || q.FXVersion != 1 {
		t.Fatalf("settlement rate or rounding incorrect: %+v", q)
	}
	if _, err := f.db.Exec(t.Context(), `UPDATE manager_ops_fx SET version=version+1,rate=7.25 WHERE base='USD' AND quote='CNY' AND day='2026-12-25' AND basis='settlement'`); err != nil {
		t.Fatal(err)
	}
	fundReview(r, q.ID, "approve", 409)
	if got := fundBooks(s, "8001001", "USD", 1)[0]; got.Held != "100.01" || got.Balance != "1000.00" {
		t.Fatalf("stale rate released funds: %+v", got)
	}
	fundReview(r, q.ID, "reject", 200)
	in.ClientID = "convert-02"
	q = fundSend(s, fundPreview(s, in, "100.01"))
	fundReview(r, q.ID, "approve", 200)
	if got := fundBooks(s, "8001001", "CNY", 1)[0]; got.Equity != "2864675.31" || got.Balance != "2856115.08" {
		t.Fatalf("bad conversion credit: %+v", got)
	}
	if _, err := f.db.Exec(t.Context(), `UPDATE manager_ops_fx SET version=version+1,rate=8 WHERE base='USD' AND quote='CNY' AND day='2026-12-25' AND basis='settlement'`); err != nil {
		t.Fatal(err)
	}
	rev := fundSend(s, fundPreview(s, fundInput{Kind: "reversal", ClientID: "fx-rev-01", OriginalID: q.ID, Reason: "按原汇率冲正"}, "725.07"))
	fundReview(r, rev.ID, "approve", 200)
	if got := fundBooks(s, "8001001", "CNY", 1)[0]; got.Equity != before.Equity || got.Balance != before.Balance {
		t.Fatalf("reversal used new rate %+v", got)
	}
	if got := fundBooks(s, "8001001", "USD", 1)[0]; got.Equity != "1000.00" || got.Held != "0.00" {
		t.Fatal("original USD amount not restored")
	}
	in.ClientID = "convert-03"
	q = fundSend(s, fundPreview(s, in, "100.01"))
	if _, err := f.db.Exec(t.Context(), `UPDATE manager_ops_currency SET version=version+1,digits=3 WHERE code='USD'`); err != nil {
		t.Fatal(err)
	}
	fundReview(r, q.ID, "approve", 409)
	fundReview(r, q.ID, "reject", 200)
}

func TestFundOpeningAndHierarchy(t *testing.T) {
	f := fundSetup(t)
	s, r := &f.admin, &f.reviewer
	openProfile(s, "931001", "自营交易", "主账户", "", 200)
	openProfile(s, "931002", "自营交易", "子账户", "931001", 200)
	openProfile(s, "931003", "自营交易", "资金账户", "", 200)
	fundBooks(s, "931001", "USD", 0)
	if got := fundBooks(s, "931001", "CNY", 1)[0]; got.PrevEquity != nil || got.Available != "0.00" {
		t.Fatal("invented history")
	}
	in := fundInput{Kind: "adjust", Account: "931001", Currency: "USD", Amount: "100.00", Reason: "初始余额", ClientID: "foreign-open-1"}
	bad := in
	for _, raw := range []string{"-1", "0", "2.123", "1e3", "0.0000000001", "-0.00"} {
		bad.Amount = raw
		s.call("POST", "funds/preview", fundJSON(s, bad), 400)
	}
	q := fundSend(s, fundPreview(s, in, "0"))
	fundBooks(s, "931001", "USD", 0)
	fundReview(r, q.ID, "approve", 200)
	if row := fundBooks(s, "931001", "USD", 1)[0]; row.Balance != "100.00" || row.PrevEquity != nil {
		t.Fatalf("new foreign currency book %+v", row)
	}
	in.Kind, in.Peer, in.ClientID, in.Amount = "allocation", "931003", "hierarchy01", "60"
	s.call("POST", "funds/preview", fundJSON(s, in), 400)
	in.Peer = "931002"
	q = fundSend(s, fundPreview(s, in, "60.00"))
	fundReview(r, q.ID, "approve", 200)
	if got := fundBooks(s, "931001", "USD", 1)[0]; got.Balance != "40.00" {
		t.Fatal("allocation source")
	}
	if got := fundBooks(s, "931002", "USD", 1)[0]; got.Balance != "60.00" {
		t.Fatal("allocation peer")
	}
	if got := fundBooks(s, "931003", "CNY", 1)[0]; got.Balance != "0.00" {
		t.Fatal("unrelated fund account changed")
	}
	child := profileFor(s, "931002").Account
	child.Status = "已停用"
	updateProfile(s, child, 200)
	child.Version++
	child.Status = "已销户"
	updateProfile(s, child, 400)
	in = fundInput{Kind: "correction", Account: "931003", Currency: "JPY", Amount: "7", Reason: "日元更正", ClientID: "correction-01"}
	preview := fundPreview(s, in, "0")
	row := profileFor(s, "931003").Account
	row.Name = "新名称"
	updateProfile(s, row, 200)
	s.call("POST", "funds/requests", fundJSON(s, preview), 409)
	q = fundSend(s, fundPreview(s, in, "0"))
	row.Version++
	row.Status = "已停用"
	updateProfile(s, row, 200)
	row.Version++
	row.Status = "已销户"
	updateProfile(s, row, 400)
	fundReview(r, q.ID, "approve", 400)
	fundReview(r, q.ID, "reject", 200)
	updateProfile(s, row, 200)
}

func TestFundMandatesAndAtomicFailure(t *testing.T) {
	f := fundSetup(t)
	s, r := &f.admin, &f.reviewer
	in := fundInput{Kind: "deposit", Account: "8001002", Currency: "CNY", Amount: "125", ClientID: "deposit-01", Reason: "模拟入金"}
	s.call("POST", "funds/preview", fundJSON(s, in), 400)
	_, err := f.db.Exec(t.Context(), `INSERT INTO manager_mandates(account,account_version,starts,template,template_version,policy,applicant,reason,state,reviewer,reviewed_at)
      VALUES('8001002',1,'2026-12-25','测试',1,'{"rights":["deposit","withdraw"]}','admin','模拟出入金','approved','operator01',now())`)
	if err != nil {
		t.Fatal(err)
	}
	q := fundSend(s, fundPreview(s, in, "0"))
	fundReview(r, q.ID, "approve", 200)
	in.Kind = "withdraw"
	in.ClientID = "withdraw-1"
	q = fundSend(s, fundPreview(s, in, "125.00"))
	if _, err := f.db.Exec(t.Context(), `UPDATE manager_mandates SET policy='{"rights":["deposit"]}'`); err != nil {
		t.Fatal(err)
	}
	fundReview(r, q.ID, "approve", 400)
	fundReview(r, q.ID, "reject", 200)
	if got := fundBooks(s, "8001002", "CNY", 1)[0]; got.Equity != "1982725.00" || got.Held != "0.00" {
		t.Fatal("revoked mandate not rechecked")
	}
	in.Kind = "transfer"
	in.Peer = "8001001"
	in.ClientID = "atomic-test"
	q = fundSend(s, fundPreview(s, in, "125.00"))
	if _, err := f.db.Exec(t.Context(), `ALTER TABLE manager_fund_ledger ADD CONSTRAINT fail_credit CHECK (delta<=0) NOT VALID`); err != nil {
		t.Fatal(err)
	}
	fundReview(r, q.ID, "approve", 500)
	if got := fundBooks(s, "8001002", "CNY", 1)[0]; got.Equity != "1982725.00" || got.Held != "125.00" {
		t.Fatalf("partial transfer or released hold %+v", got)
	}
	if got := fundBooks(s, "8001001", "CNY", 1)[0]; got.Equity != "2863950.24" {
		t.Fatal("partial credit")
	}
	fundReview(r, q.ID, "reject", 200)
}

func TestFundPermissionOnBothLegs(t *testing.T) {
	f := fundSetup(t)
	s, r := &f.admin, &f.reviewer
	in := fundInput{Kind: "transfer", Account: "8001001", Currency: "CNY", Amount: "50", Peer: "8001002", ClientID: "scoped-test", Reason: "权限变化"}
	q := fundSend(s, fundPreview(s, in, "50.00"))
	const path = "funds/requests?kind=transfer&currency=CNY&account=8001002&size=1"
	if !strings.Contains(r.call("GET", path, "", 200).Body.String(), `"total":1`) {
		t.Fatal("peer filter missed")
	}
	s.call("PUT", "access/groups", `{"name":"独立复核","role":"资金复核","allAccounts":false,"accounts":["8001001"],"version":1,"reason":"收窄范围"}`, 200)
	r.signInWith("operator01", accessPassword+"-changed")
	if !strings.Contains(r.call("GET", path, "", 200).Body.String(), `"total":0`) {
		t.Fatal("transfer peer leaked")
	}
	fundReview(r, q.ID, "approve", 404)
	fundReview(r, q.ID, "reject", 404)
	r.call("GET", "funds/balances?account=8001002", "", 404)
	s.call("PUT", "access/roles", `{"name":"资金复核","permissions":["accounts.read","funds.read","funds.write"],"version":1,"reason":"换岗"}`, 200)
	r.signInWith("operator01", accessPassword+"-changed")
	in.ClientID = "scoped-test2"
	r.call("POST", "funds/preview", fundJSON(r, in), 404)
	in.Peer = ""
	in.Kind = "adjust"
	in.Amount = "-10"
	q = fundSend(r, fundPreview(r, in, "10.00"))
	s.call("PUT", "access/users", `{"username":"operator01","enabled":false,"group":"独立复核","version":2,"reason":"停用"}`, 200)
	fundReview(s, q.ID, "approve", 409)
	fundReview(s, q.ID, "reject", 200)
}

func TestFundPortfolioCutoff(t *testing.T) {
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	const baseline = "2026-12-25T07:00:00.000000Z"
	check := func(q, want string) {
		t.Helper()
		var page struct {
			AsOf      string
			UpdatedAt *string
		}
		w := s.call("GET", "accounts?size=1&days=0&"+q, "", 200)
		if err := json.Unmarshal(w.Body.Bytes(), &page); err != nil || page.AsOf != "2026-12-25T15:00:00+08:00" ||
			(want == "") != (page.UpdatedAt == nil) || page.UpdatedAt != nil && *page.UpdatedAt != want {
			t.Fatalf("wrong cutoff for %s: %+v", q, page)
		}
	}
	check("id=999999", "")
	check("id=8001001", baseline)
	if _, err := db.Exec(t.Context(), `UPDATE manager_fund_balances SET updated_at='2026-12-26T01:02:03.456789Z'
        WHERE account_id='8001005' OR currency='USD'`); err != nil {
		t.Fatal(err)
	}
	check("id=8001001", baseline)
	check("group=自营交易", "2026-12-26T01:02:03.456789Z")
}
