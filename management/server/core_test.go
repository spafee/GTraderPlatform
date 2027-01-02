package main

import (
	"context"
	"crypto/rand"
	"encoding/csv"
	"encoding/hex"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"strings"
	"testing"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

func testDB(t *testing.T) *pgxpool.Pool {
	t.Helper()
	t.Setenv("MANAGER_DATA_PROFILE", "demo")
	return profileDB(t)
}
func profileDB(t *testing.T) *pgxpool.Pool {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	scoped := emptyTestSchema(t, ctx)
	if err := initialize(ctx, scoped); err != nil {
		t.Fatal(err)
	}
	return scoped
}

func emptyTestSchema(t *testing.T, ctx context.Context) *pgxpool.Pool {
	t.Helper()
	dsn := os.Getenv("TEST_DATABASE_URL")
	if dsn == "" {
		t.Skip("set TEST_DATABASE_URL to test in a separate temporary PostgreSQL schema")
	}
	db, err := pgxpool.New(ctx, dsn)
	if err != nil {
		t.Fatal("open test database")
	}
	t.Cleanup(db.Close)
	var nonce [12]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		t.Fatal(err)
	}
	name := "manager_test_" + hex.EncodeToString(nonce[:])
	schema := pgx.Identifier{name}.Sanitize()
	if _, err = db.Exec(ctx, "CREATE SCHEMA "+schema); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if _, err := db.Exec(context.Background(), "DROP SCHEMA "+schema+" CASCADE"); err != nil {
			t.Error(err)
		}
	})
	cfg := db.Config()
	cfg.ConnConfig.RuntimeParams["search_path"] = name
	scoped, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(scoped.Close)
	return scoped
}

func testPassword(name string) string { return "test-only-fixture-" + name }
func testRouter(t *testing.T, db *pgxpool.Pool) http.Handler {
	t.Helper()
	gin.SetMode(gin.TestMode)
	auth, err := newSessions(db, testPassword("admin"), testPassword("viewer"))
	if err != nil {
		t.Fatal(err)
	}
	return router(db, auth, "")
}

type clientFixture struct {
	t      *testing.T
	r      http.Handler
	cookie *http.Cookie
}

func (s *clientFixture) call(method, path, body string, status int) *httptest.ResponseRecorder {
	s.t.Helper()
	req := httptest.NewRequest(method, "/api/"+path, strings.NewReader(body))
	if s.cookie != nil {
		req.AddCookie(s.cookie)
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("X-GTrader-Request", "1")
	w := httptest.NewRecorder()
	s.r.ServeHTTP(w, req)
	if w.Code != status {
		s.t.Fatalf("%s %s: HTTP %d, want %d, %.180s", method, path, w.Code, status, w.Body.String())
	}
	return w
}

func (s *clientFixture) signIn(name string) {
	s.t.Helper()
	w := s.call("POST", "login", `{"username":"`+name+`","password":"`+testPassword(name)+`"}`, 200)
	cookies := w.Result().Cookies()
	if len(cookies) != 1 || !cookies[0].HttpOnly || cookies[0].SameSite != http.SameSiteStrictMode {
		s.t.Fatal("invalid session cookie attributes")
	}
	s.cookie = cookies[0]
}

func TestSessionsAndRoles(t *testing.T) {
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.call("GET", "accounts", "", 401)
	s.call("POST", "login", `{"username":"viewer","password":"bogus"}`, 401)
	s.signIn("viewer")
	s.call("GET", "me", "", 200)
	s.call("GET", "accounts", "", 200)
	s.call("GET", "accounts/export", "", 403)
	s.call("GET", "audit", "", 403)
	s.call("POST", "accounts", "{}", 403)
	s.call("PUT", "accounts/8001001", "{}", 403)
	w := httptest.NewRecorder()
	req := httptest.NewRequest("POST", "/api/logout", nil)
	req.AddCookie(s.cookie)
	req.Header.Set("Content-Type", "application/json")
	s.r.ServeHTTP(w, req)
	if w.Code != 403 {
		t.Fatal("missing custom request header accepted")
	}
	s.call("POST", "logout", "{}", 200)
	s.call("GET", "me", "", 401)
	s.signIn("admin")
	w = s.call("GET", "audit", "", 200)
	var entries struct{ Items []auditEntry }
	if err := json.Unmarshal(w.Body.Bytes(), &entries); err != nil || len(entries.Items) != 3 || entries.Items[1].Action != "退出" {
		t.Fatal("login/logout audit missing")
	}
}

type accountsResult struct {
	Revision          string
	Items             []account
	Summary           summary
	Groups            []grouped
	Trend             []snapshot
	AlertCount, Total int
}

func (s *clientFixture) list(q string) accountsResult {
	s.t.Helper()
	var out accountsResult
	w := s.call("GET", "accounts?"+q, "", 200)
	if err := json.Unmarshal(w.Body.Bytes(), &out); err != nil {
		s.t.Fatal(err)
	}
	return out
}

func TestBalancesAndFilters(t *testing.T) {
	s := clientFixture{t: t, r: testRouter(t, testDB(t))}
	s.signIn("admin")
	all := s.list("size=1&days=90")
	if len(all.Items) != 1 || all.Items[0].ID != "8001001" || all.Total != 12 || all.AlertCount != 2 || len(all.Groups) != 4 || len(all.Trend) != 90 {
		t.Fatalf("unexpected first row or counts: %v %d %d %d %d", all.Items, all.Total, all.AlertCount, len(all.Groups), len(all.Trend))
	}
	if all.Summary.Equity != "12978572.69" || all.Summary.Margin != "5033237.00" || all.Summary.Available != "7945335.69" ||
		all.Summary.Risk == nil || *all.Summary.Risk != "38.78" {
		t.Fatalf("bad aggregate %+v", all.Summary)
	}
	last := all.Trend[89]
	if last.Date != tradeDay || last.Equity != all.Summary.Equity || last.PnL != all.Summary.PnL || last.Margin != all.Summary.Margin ||
		last.Available != all.Summary.Available || all.Trend[88].Equity != "12863057.59" {
		t.Fatalf("inconsistent history %v %v %+v", last, all.Trend[88], all.Summary)
	}
	if e := s.list("q=missing"); e.Items == nil || e.Groups == nil || e.Trend == nil || e.Total != 0 || e.Summary.Risk != nil {
		t.Fatalf("empty query result %v", e)
	}
	if s.list("q=800100").Total < 2 || s.list("id=800100").Total != 0 {
		t.Fatal("exact account selection must not match ID prefixes")
	}
	exact := s.list("id=8001001")
	if exact.Total != 1 || len(exact.Items) != 1 || len(exact.Groups) != 1 || exact.Items[0].ID != "8001001" || exact.Items[0].Equity != exact.Summary.Equity {
		t.Fatal("drilldown must filter both rows and totals")
	}
	s.call("GET", "accounts?id=abc", "", 400)
	f := s.list("group=量化策略&page=2&size=1&sort=equity&dir=asc&days=7")
	if len(f.Trend) != 7 || f.Total != 4 || len(f.Items) != 1 || f.Items[0].ID != "8001008" {
		t.Fatal("filtered page or sort mismatch")
	}
	f = s.list("alert=true&sort=risk")
	if len(f.Items) != 2 || f.Items[0].ID != "8001009" {
		t.Fatal("risk threshold")
	}
	s.call("GET", "accounts?sort=unsupported", "", 400)
	s.call("GET", "accounts?page=-1", "", 400)
	w := s.call("GET", "accounts/export?group=量化策略&page=2&size=1&sort=equity&dir=asc&revision="+all.Revision, "", 200)
	records, err := csv.NewReader(w.Body).ReadAll()
	if err != nil || len(records) != 5 || records[2][1] != "8001008" {
		t.Fatalf("CSV must use entire filtered scope %v", err)
	}
}

func TestAccountMutationAndAudit(t *testing.T) {
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	const body = `{"id":"000900719925474099","name":"测试账户","group":"自营交易","status":"只平仓","marginRate":"14.01","openRate":"0.003001","closeRate":"0","todayRate":"0.03","reason":"审批通过"}`
	for _, invalid := range []string{
		strings.Replace(body, "14.01", "0", 1),
		strings.Replace(body, "14.01", "100.000001", 1),
		strings.Replace(body, "0.003001", "0.0030001", 1),
		strings.Replace(body, "审批通过", " ", 1),
		strings.Replace(body, "只平仓", "未知", 1),
		strings.Replace(body, `"name"`, `"equity":"999","name"`, 1),
	} {
		s.call("POST", "accounts", invalid, 400)
	}
	s.call("POST", "accounts", body, 200)
	s.call("POST", "accounts", body, 409)
	const endpoint = "accounts/000900719925474099"
	const edited = `{"id":"000900719925474099","name":"测试账户","group":"资产管理","status":"已冻结","marginRate":"20","openRate":"0.003001","closeRate":"0","todayRate":"0.03","reason":"暂停使用","version":1}`
	s.call("PUT", "accounts/8001001", edited, 400)
	s.call("PUT", endpoint, edited, 200)
	s.call("PUT", endpoint, edited, 409)
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	got := s.list("q=000900719925474099")
	if got.Total != 1 || len(got.Items) != 1 || len(got.Trend) != 1 || got.Summary.Risk != nil || got.Items[0].Equity != "0.00" {
		t.Fatalf("new account must have no fabricated history or risk: %+v", got)
	}
	a := got.Items[0]
	if a.Group != "资产管理" || a.Status != "已冻结" || a.Version != 2 || a.MarginRate != "20.000000" || a.OpenRate != "0.003001" {
		t.Fatalf("failed to persist account %+v", a)
	}
	w := s.call("GET", "audit?q=000900719925474099", "", 200)
	var log struct {
		Items []struct {
			Before                           *settings
			After                            settings
			Username, Target, Action, Reason string
		}
	}
	if err := json.Unmarshal(w.Body.Bytes(), &log); err != nil || len(log.Items) != 2 {
		t.Fatalf("invalid audit records %v %+v", err, log)
	}
	u := log.Items[0]
	if u.Username != "admin" || u.Action != "修改账户" || u.Target != a.ID || u.Before == nil || u.Before.Version != 1 ||
		u.After != a.settings || u.Reason != "暂停使用" || log.Items[1].Before != nil {
		t.Fatalf("invalid change audit %+v", log)
	}
	if _, err := db.Exec(t.Context(), `ALTER TABLE manager_audit ADD CONSTRAINT stop_updates CHECK (action<>'修改账户') NOT VALID`); err != nil {
		t.Fatal(err)
	}
	s.call("PUT", endpoint, strings.Replace(edited, `"version":1`, `"version":2`, 1), 500)
	if a := s.list("q=000900719925474099").Items[0]; a.Version != 2 {
		t.Fatal("failed audit must roll back account update")
	}
}

func TestConcurrentVersionAndExport(t *testing.T) {
	s := clientFixture{t: t, r: testRouter(t, testDB(t))}
	s.signIn("admin")
	const export = "accounts/export?group=自营交易"
	s.call("GET", export, "", 400)
	old := s.list("group=自营交易")
	original := old.Items[0]
	// Two operators changing the same account may not both win. The new
	// version leaves this group, so the old export must be rejected.
	start := make(chan struct{})
	responses := make(chan int, 2)
	for _, name := range []string{"方案甲", "方案乙"} {
		in := accountInput{settings: original.settings, Reason: "变更账户组"}
		in.Name = name
		in.Group = "资产管理"
		b, err := json.Marshal(in)
		if err != nil {
			t.Fatal(err)
		}
		go func() {
			req := httptest.NewRequest(http.MethodPut, "/api/accounts/"+in.ID, strings.NewReader(string(b)))
			req.AddCookie(s.cookie)
			req.Header.Set("Content-Type", "application/json")
			req.Header.Set("X-GTrader-Request", "1")
			w := httptest.NewRecorder()
			<-start
			s.r.ServeHTTP(w, req)
			responses <- w.Code
		}()
	}
	close(start)
	codes := map[int]int{}
	for range 2 {
		codes[<-responses]++
	}
	if codes[200] != 1 || codes[409] != 1 {
		t.Fatalf("inconsistent concurrent write: %v", codes)
	}
	next := s.list("group=自营交易")
	if old.Revision == next.Revision || next.Total != old.Total-1 {
		t.Fatalf("revision did not follow member change")
	}
	s.call("GET", export+"&revision="+old.Revision, "", 409)
	out := s.call("GET", export+"&revision="+next.Revision, "", 200)
	if strings.Contains(out.Body.String(), original.ID) {
		t.Fatal("export includes former member")
	}
	entries := s.call("GET", "audit?q=导出明细", "", 200)
	var events struct{ Items []auditEntry }
	if err := json.Unmarshal(entries.Body.Bytes(), &events); err != nil || len(events.Items) != 1 {
		t.Fatal("stale export recorded as successful")
	}
}

// This verifies financial totals and page boundaries, not a latency target.
func TestLargePortfolioScope(t *testing.T) {
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	_, err := db.Exec(t.Context(), `INSERT INTO manager_accounts(id,name,group_name,status,equity,margin)
    SELECT (70000000+n)::text, '分页样本'||n::text,'量化策略','正常', 100.01, 40.00
    FROM generate_series(1,10001) AS n`)
	if err != nil {
		t.Fatal(err)
	}
	const scope = "q=分页样本&sort=id&dir=asc"
	last := s.list(scope + "&size=100&page=101&days=0")
	if last.Total != 10001 || len(last.Items) != 1 || last.Items[0].ID != "70010001" || last.Summary.Equity != "1000200.01" ||
		last.Summary.Available != "600160.01" || last.Trend == nil || len(last.Trend) != 0 || last.Groups == nil || len(last.Groups) != 0 {
		t.Fatalf("incorrect last page totals %d %+v", last.Total, last.Summary)
	}
	charts := s.list(scope + "&size=1&days=7")
	if charts.Summary.Equity != last.Summary.Equity || len(charts.Trend) != 1 || charts.Trend[0].Equity != last.Summary.Equity ||
		len(charts.Groups) != 1 || charts.Groups[0].Count != last.Total || charts.Groups[0].Equity != last.Summary.Equity {
		t.Fatal("chart scope differs from paginated totals")
	}
	s.call("GET", "accounts?days=bogus", "", 400)
	s.call("GET", "accounts/export?"+scope+"&revision="+last.Revision, "", 400)
	s.call("GET", "accounts/export?id=70010001&revision="+last.Revision, "", 200)
}
