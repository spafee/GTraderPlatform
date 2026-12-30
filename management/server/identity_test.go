package main

import (
	"encoding/json"
	"net/http/httptest"
	"strings"
	"testing"
)

func TestIdentityBuiltinRotationAndRestart(t *testing.T) {
	db := testDB(t)
	a, b := clientFixture{t: t, r: testRouter(t, db)}, clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("admin")
	b.signIn("admin")
	a.call("POST", "password", `{"currentPassword":"wrong","newPassword":"New-Example123"}`, 400)
	a.call("POST", "password", `{"currentPassword":"`+testPassword("admin")+`","newPassword":"123456"}`, 400)
	w := a.call("POST", "password", `{"currentPassword":"`+testPassword("admin")+`","newPassword":"New-Example123"}`, 200)
	if cookies := w.Result().Cookies(); len(cookies) != 1 || cookies[0].MaxAge >= 0 {
		t.Fatal("password change did not expire session cookie")
	}
	a.call("GET", "me", "", 401)
	b.call("GET", "me", "", 401)
	b.r = testRouter(t, db)
	b.call("POST", "login", `{"username":"admin","password":"`+testPassword("admin")+`"}`, 401)
	b.signInWith("admin", "New-Example123")
	a.signIn("viewer")
	a.call("POST", "access/reset-password", "{}", 403)
	b.call("POST", "access/reset-password", `{"username":"admin","version":2,"newPassword":"Reset-Example123","reason":"本人"}`, 400)
	const reset = `{"username":"viewer","version":1,"newPassword":"Reset-Example123","reason":"临时登录"}`
	b.call("POST", "access/reset-password", reset, 200)
	b.call("POST", "access/reset-password", reset, 409)
	a.call("GET", "me", "", 401)
	a.signInWith("viewer", "Reset-Example123")
	var me principal
	if err := json.Unmarshal(a.call("GET", "me", "", 200).Body.Bytes(), &me); err != nil || !me.MustChangePassword {
		t.Fatal("reset did not restrict login")
	}
	a.call("GET", "accounts", "", 403)
	a.call("GET", "live", "", 403)
	a.call("POST", "password", `{"currentPassword":"Reset-Example123","newPassword":"Reset-Example123"}`, 400)
	a.call("POST", "password", `{"currentPassword":"Reset-Example123","newPassword":"Viewer-Example123"}`, 200)
	a.signInWith("viewer", "Viewer-Example123")
	a.call("GET", "accounts", "", 200)
	var leaked bool
	if err := db.QueryRow(t.Context(), `SELECT EXISTS(SELECT FROM manager_audit a WHERE row_to_json(a)::text ~ 'Example123|test-only-fixture|password_hash|\$2[aby]\$')`).Scan(&leaked); err != nil || leaked {
		t.Fatal("audit credential leak", err)
	}
}

func TestIdentityThrottleAndLock(t *testing.T) {
	db := testDB(t)
	admin, user := clientFixture{t: t, r: testRouter(t, db)}, clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	user.signIn("viewer")
	const wrong = `{"username":"viewer","password":"wrong"}`
	for range 4 {
		user.call("POST", "login", wrong, 401)
	}
	other := clientFixture{t: t, r: admin.r}
	other.call("POST", "login", wrong, 429)
	user.call("POST", "login", `{"username":"viewer","password":"`+testPassword("viewer")+`"}`, 429)
	if _, err := db.Exec(t.Context(), "UPDATE manager_users SET locked_until=now()-interval '1 second' WHERE username='viewer'"); err != nil {
		t.Fatal(err)
	}
	user.signIn("viewer")
	other.signIn("viewer")
	admin.call("POST", "access/lock", `{"username":"viewer","locked":true,"reason":"暂停访问","version":1}`, 200)
	user.call("GET", "me", "", 401)
	other.call("GET", "me", "", 401)
	user.call("POST", "login", `{"username":"viewer","password":"`+testPassword("viewer")+`"}`, 401)
	admin.call("POST", "access/lock", `{"username":"viewer","locked":false,"reason":"恢复访问","version":2}`, 200)
	user.signIn("viewer")
}

func TestIdentitySingleAccount(t *testing.T) {
	admin, user := accessFixture(t)
	const create = `{"username":"client01","accountId":"8001001","password":"Sample-Client123","reason":"核对单户"}`
	admin.call("POST", "access/account-login", strings.Replace(create, "8001001", "9999999", 1), 400)
	admin.call("POST", "access/account-login", create, 200)
	admin.call("POST", "access/account-login", strings.Replace(create, "client01", "client02", 1), 409)
	admin.call("PUT", "access/users", `{"username":"client01","group":"团队一","version":1,"enabled":true,"reason":"更改范围"}`, 409)
	user.signInWith("client01", "Sample-Client123")
	user.call("GET", "accounts", "", 403)
	user.call("POST", "logout", "", 200)
	user.firstLogin("client01", "Sample-Client123")
	if p := user.list(""); p.Total != 1 || p.Items[0].ID != "8001001" {
		t.Fatal("account mapping scope")
	}
	user.call("GET", "trades?account=8001002", "", 404)
	user.call("POST", "accounts", "{}", 403)
	user.call("GET", "access", "", 403)
	admin.call("POST", "access/reset-password", `{"username":"client01","version":2,"newPassword":"Next-Client123","reason":"申请重置"}`, 200)
	user.call("GET", "me", "", 401)
	user.firstLogin("client01", "Next-Client123")
	if p := user.list(""); p.Total != 1 || p.Items[0].ID != "8001001" {
		t.Fatal("reset changed scope")
	}
}

func TestIdentityConcurrentPasswordChange(t *testing.T) {
	db := testDB(t)
	a, b := clientFixture{t: t, r: testRouter(t, db)}, clientFixture{t: t, r: testRouter(t, db)}
	a.signIn("viewer")
	b.signIn("viewer")
	done := make(chan int, 2)
	for i, s := range []clientFixture{a, b} {
		go func() {
			req := httptest.NewRequest("POST", "/api/password", strings.NewReader(`{"currentPassword":"`+testPassword("viewer")+`","newPassword":"`+[]string{"Changed-Example123", "Second-Example123"}[i]+`"}`))
			req.AddCookie(s.cookie)
			req.Header.Set("Content-Type", "application/json")
			req.Header.Set("X-GTrader-Request", "1")
			w := httptest.NewRecorder()
			s.r.ServeHTTP(w, req)
			done <- w.Code
		}()
	}
	x, y := <-done, <-done
	if x == 200 {
		x, y = y, x
	}
	if y != 200 || x != 401 {
		t.Fatalf("concurrent changes: %d %d", x, y)
	}
	a.call("GET", "me", "", 401)
	b.call("GET", "me", "", 401)
}

func TestIdentityRunBinding(t *testing.T) {
	t.Setenv("MANAGER_DATA_PROFILE", "runtime")
	t.Setenv("MANAGER_OBSERVATION_RUN", "sample")
	t.Setenv("MANAGER_OBSERVATION_DIR", t.TempDir())
	db := profileDB(t)
	if _, err := db.Exec(t.Context(), `INSERT INTO manager_v2_checks(run,observed,segments,confirmed,frozen) VALUES('sample',2,2,1,true);
 INSERT INTO manager_v2_proofs(run,line,day,account,kind,body,comparison) VALUES
 ('sample',1,'2026-12-25','77','funds','{"account":"77","term":"1"}','independent'),
 ('sample',2,'2026-12-25','88','funds','{"account":"88","term":"1"}','independent'),
 ('other',1,'2026-12-25','77','funds','{"account":"77","term":"1"}','independent'),
 ('other',2,'2026-12-25','99','funds','{"account":"99","term":"1"}','independent')`); err != nil {
		t.Fatal(err)
	}
	admin, user := clientFixture{t: t, r: testRouter(t, db)}, clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	admin.call("POST", "access/roles", "{}", 403)
	const create = `{"username":"client01","accountId":"77","accountRun":"sample","password":"Sample-Client123","reason":"核对单户"}`
	admin.call("POST", "access/account-login", strings.Replace(create, "77", "99", 1), 400)
	admin.call("POST", "access/account-login", create, 200)
	user.firstLogin("client01", "Sample-Client123")
	body := user.call("GET", "run/records", "", 200).Body.String()
	if !strings.Contains(body, `"77"`) || strings.Contains(body, `"88"`) {
		t.Fatal(body)
	}
	t.Setenv("MANAGER_OBSERVATION_RUN", "other")
	user.call("GET", "me", "", 401)
	user.call("POST", "login", `{"username":"client01","password":"Sample-Client123-changed"}`, 401)
	stale := strings.Replace(create, "client01", "client02", 1)
	admin.call("POST", "access/account-login", stale, 409)
	admin.call("POST", "access/account-login", strings.Replace(stale, "sample", "other", 1), 200)
}
