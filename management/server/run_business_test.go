package main

import (
	"encoding/json"
	"github.com/jackc/pgx/v5/pgxpool"
	"net/http/httptest"
	"os"
	"os/exec"
	"strings"
	"testing"
)

func verifiedBusinessDB(t *testing.T) *pgxpool.Pool {
	t.Helper()
	if os.Getenv("MANAGER_TEST_OBSERVATIONS") == "" || os.Getenv("MANAGER_INSPECT_BINARY") == "" {
		t.Skip("requires independent continuous trading evidence")
	}
	t.Setenv("MANAGER_DATA_PROFILE", "runtime")
	t.Setenv("MANAGER_OBSERVATION_RUN", "business")
	t.Setenv("MANAGER_OBSERVATION_DIR", os.Getenv("MANAGER_TEST_OBSERVATIONS"))
	db := profileDB(t)
	if err := inspectRun(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	if err := sampleRuntime(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	old, day, cut := tradeDay, runtimeDay, runtimeCut
	t.Cleanup(func() { tradeDay, runtimeDay, runtimeCut = old, day, cut })
	if err := bindRunDay(t.Context(), db); err != nil || runtimeDay == "" {
		t.Fatal(err, runtimeDay)
	}
	return db
}
func TestRunBusiness(t *testing.T) {
	db := verifiedBusinessDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	if len(businessViews) != 19 {
		t.Fatal("business coverage")
	}
	for page := range businessViews {
		t.Run(page, func(t *testing.T) {
			c := s
			c.t = t
			base := "run/business?page=" + page
			var result struct {
				Columns  []string
				Items    [][]*string
				Run, Cut string
				Frozen   bool
				Next     int
			}
			body := c.call("GET", base, "", 200).Body.Bytes()
			if err := json.Unmarshal(body, &result); err != nil || result.Run != "business" || result.Frozen || len(result.Items) == 0 || len(result.Columns) != len(result.Items[0]) {
				t.Fatalf("%s: %s", page, body)
			}
			if page == "ledger" && (result.Next == 0 || len(result.Items) != 50) {
				t.Fatal("cost pagination")
			}
			if page == "stats" && len(result.Items) != 8 {
				t.Fatal("must not sum across segments")
			}
			c.call("GET", base+"&after=1&cut=stale", "", 409)
			if !strings.Contains(c.call("GET", base+"&account=noSuchAccount", "", 200).Body.String(), `"items":[]`) {
				t.Fatal("filter")
			}
		})
	}
	s.call("GET", "run/business?page=other", "", 400)
	s.call("GET", "accounts", "", 200)
	s.call("GET", "market-schedule?market=SIMX", "", 200)
	s.call("GET", "monitor", "", 200)
	s.call("GET", "approvals", "", 200)
	s.call("GET", "reports/options", "", 200)
	s.call("GET", "settlements/options", "", 200)
	s.call("GET", "trading/orders?source=simulation", "", 400)
	s.call("GET", "trades?account=8001001", "", 404)
	s.call("POST", "access/roles", `{"name":"核对岗","permissions":["accounts.read","funds.read","trades.read"],"version":0,"reason":"建立角色"}`, 200)
	s.call("POST", "access/groups", `{"name":"团队一","role":"核对岗","allAccounts":true,"groups":[],"accounts":[],"version":0,"reason":"分配范围"}`, 200)
	s.call("POST", "access/users", `{"username":"operator01","password":"`+accessPassword+`","group":"团队一","enabled":true,"version":0,"reason":"新增用户"}`, 200)
	op := clientFixture{t: t, r: s.r}
	signInOperator(&op, accessPassword)
	op.call("GET", "accounts", "", 200)
	op.call("GET", "run/records", "", 403)
	op.call("GET", "run/business?page=stats", "", 403)
	s.call("POST", "access/account-login", `{"username":"client01","accountId":"10","accountRun":"business","password":"Sample-Client123","reason":"交易查询"}`, 200)
	op.firstLogin("client01", "Sample-Client123")
	op.call("GET", "run/records", "", 200)
	op.call("GET", "accounts", "", 403)
	op.call("GET", "run/business?page=stats", "", 403)
	var n int
	if err := db.QueryRow(t.Context(), "SELECT count(*) FROM manager_accounts").Scan(&n); err != nil || n != 0 {
		t.Fatal("seed accounts", n, err)
	}
	v := clientFixture{t: t, r: testRouter(t, db)}
	v.signIn("viewer")
	v.call("GET", "run/business?page=stats", "", 403)
	if _, err := db.Exec(t.Context(), "UPDATE manager_v2_checks SET frozen=true"); err != nil {
		t.Fatal(err)
	}
	s.call("POST", "accounts", "{}", 409)
}
func TestRuntimeBrowser(t *testing.T) {
	if os.Getenv("MANAGER_BROWSER_TESTS") != "1" {
		t.Skip("browser disabled")
	}
	db := verifiedBusinessDB(t)
	auth, err := newSessions(db, testPassword("admin"), testPassword("viewer"))
	if err != nil {
		t.Fatal(err)
	}
	srv := httptest.NewServer(router(db, auth, "../web/dist"))
	defer srv.Close()
	cmd := exec.Command("npm", "run", "test:e2e", "--", "e2e/runtime.spec.ts")
	cmd.Dir = "../web"
	cmd.Env = append(os.Environ(), "MANAGER_RUNTIME_BROWSER=1", "MANAGER_E2E_URL="+srv.URL, "TEST_DATABASE_URL=", "DATABASE_URL=", "MANAGER_ADMIN_PASSWORD=", "MANAGER_VIEWER_PASSWORD=")
	cmd.Stdout = os.Stdout
	cmd.Stderr = os.Stderr
	if err := cmd.Run(); err != nil {
		t.Fatal(err)
	}
}
