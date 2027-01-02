package main

import (
	"crypto/rand"
	"encoding/json"
	"github.com/pquerna/otp/totp"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func setupTestMFA(t *testing.T) {
	t.Helper()
	path := filepath.Join(t.TempDir(), "wrapping-key")
	key := make([]byte, 32)
	if _, err := rand.Read(key); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, key, 0600); err != nil {
		t.Fatal(err)
	}
	t.Setenv("MANAGER_MFA_KEY_FILE", path)
}

func TestMFALifecycle(t *testing.T) {
	db := testDB(t)
	t.Setenv("MANAGER_MFA_KEY_FILE", "")
	missing := testRouter(t, db)
	c := clientFixture{t: t, r: missing}
	c.signIn("admin")
	const password = `"password":"test-only-fixture-admin"`
	const start = `{"action":"begin",` + password + `}`
	c.call("POST", "mfa", start, 503)
	setupTestMFA(t)
	now := time.Unix(1800000000, 0)
	replica := func() http.Handler {
		a, err := newSessions(db, testPassword("admin"), testPassword("viewer"))
		if err != nil {
			t.Fatal(err)
		}
		a.factor.now = func() time.Time { return now }
		return router(db, a, "")
	}
	c.r = replica()
	peer := clientFixture{t: t, r: replica()}
	peer.signIn("admin")
	c.call("POST", "mfa", `{"action":"begin","password":"wrong"}`, 400)
	var enrollment struct{ Secret, Ticket string }
	w := c.call("POST", "mfa", start, 200)
	if json.Unmarshal(w.Body.Bytes(), &enrollment) != nil || len(enrollment.Secret) != 32 || enrollment.Ticket == "" || !strings.Contains(w.Header().Get("Cache-Control"), "no-store") {
		t.Fatal("invalid enrollment")
	}
	otpAt := func(delta int) string {
		code, err := totp.GenerateCode(enrollment.Secret, now.Add(time.Duration(delta)*30*time.Second))
		if err != nil {
			t.Fatal(err)
		}
		return code
	}
	previous := otpAt(-1)
	confirm := `{"action":"confirm","ticket":"` + enrollment.Ticket + `","code":"` + previous + `"}`
	peer.call("POST", "mfa", confirm, 400)
	now = now.Add(5 * time.Minute)
	c.call("POST", "mfa", confirm, 400)
	now = now.Add(-5 * time.Minute)
	c.call("POST", "mfa", confirm, 200)
	peer.call("GET", "me", "", 401)
	c.call("GET", "me", "", 401)
	const login = `{"username":"admin",` + password
	c.r = missing
	c.call("POST", "login", login+`}`, 503)
	c.r = replica()
	c.call("POST", "login", login+`}`, 401)
	c.call("POST", "login", login+`,"code":"`+previous+`"}`, 401)
	code := otpAt(0)
	// Both replicas attempt the same valid code at the same logical time.
	results := make(chan *httptest.ResponseRecorder, 2)
	for _, handler := range []http.Handler{c.r, peer.r} {
		go func() {
			req := httptest.NewRequest("POST", "/api/login", strings.NewReader(login+`,"code":"`+code+`"}`))
			req.Header.Set("Content-Type", "application/json")
			req.Header.Set("X-GTrader-Request", "1")
			out := httptest.NewRecorder()
			handler.ServeHTTP(out, req)
			results <- out
		}()
	}
	accepted := 0
	for range 2 {
		res := <-results
		if res.Code == 200 {
			accepted++
			c.cookie = res.Result().Cookies()[0]
		} else if res.Code != 401 {
			t.Errorf("login status %d", res.Code)
		}
	}
	if accepted != 1 {
		t.Fatal("expected exactly one acceptance", accepted)
	}
	if !strings.Contains(c.call("GET", "mfa", "", 200).Body.String(), `"enabled":true`) {
		t.Fatal("factor missing")
	}
	c.call("POST", "mfa", start, 409)
	c.call("POST", "mfa", `{"action":"disable",`+password+`,"code":"`+code+`"}`, 400)
	now = now.Add(30 * time.Second)
	c.call("POST", "mfa", `{"action":"disable",`+password+`,"code":"`+otpAt(0)+`"}`, 200)
	c.call("GET", "me", "", 401)
	c.signIn("admin")
	var leaked bool
	if err := db.QueryRow(t.Context(), `SELECT EXISTS(SELECT FROM manager_audit a WHERE strpos(row_to_json(a)::text,$1)>0 OR strpos(row_to_json(a)::text,$2)>0 OR strpos(row_to_json(a)::text,'test-only-fixture')>0)`, enrollment.Secret, enrollment.Ticket).Scan(&leaked); err != nil || leaked {
		t.Fatal("audit disclosure", err)
	}
}
