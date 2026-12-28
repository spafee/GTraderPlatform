package main

import (
	"encoding/json"
	"fmt"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5"
)

func releaseChecker(t *testing.T, s *clientFixture) clientFixture {
	t.Helper()
	s.call("POST", "access/roles", `{"name":"独立结算复核","permissions":["accounts.read","funds.read","trades.read","settlement.read","review"],"reason":"结算复核"}`, 200)
	s.call("POST", "access/groups", `{"name":"结算复核组","allAccounts":true,"role":"独立结算复核","reason":"结算演练"}`, 200)
	s.call("POST", "access/users", `{"username":"releasecheck","enabled":true,"password":"Release-Test1234","group":"结算复核组","reason":"独立复核"}`, 200)
	checker := clientFixture{t: t, r: s.r}
	w := checker.call("POST", "login", `{"username":"releasecheck","password":"Release-Test1234"}`, 200)
	checker.cookie = w.Result().Cookies()[0]
	return checker
}
func prepareRelease(t *testing.T, s *clientFixture, day string) releaseCommand {
	t.Helper()
	reviewer := releaseChecker(t, s)
	w := s.call("POST", "platform/capture", fmt.Sprintf(`{"day":"%s","reason":"结算演练"}`, day), 200)
	var capture platformRecord
	if err := json.Unmarshal(w.Body.Bytes(), &capture); err != nil || capture.Evidence == nil {
		t.Fatal("missing proof", err)
	}
	input := releaseCommand{Day: day, Cutoff: capture.Evidence.Cutoff, Generation: capture.Evidence.Generation, Reason: "核对单市场离线账本"}
	reviewer.call("POST", "release/request", bulkBody(t, input), 403)
	input.Cutoff++
	s.call("POST", "release/request", bulkBody(t, input), 409)
	input.Cutoff--
	req := s.call("POST", "release/request", bulkBody(t, input), 200)
	var result struct{ ID string }
	if json.Unmarshal(req.Body.Bytes(), &result) != nil || result.ID == "" {
		t.Fatal("no batch")
	}
	s.call("POST", "release/request", bulkBody(t, input), 409)
	input.ID = result.ID
	s.call("POST", "release/submit", bulkBody(t, input), 409)
	ok := true
	input.Approve = &ok
	s.call("POST", "release/review", bulkBody(t, input), 409)
	reviewer.call("POST", "release/review", bulkBody(t, input), 200)
	reviewer.call("POST", "release/review", bulkBody(t, input), 409)
	input.Approve = nil
	return input
}
func seedRelease(t *testing.T, s *clientFixture, day string) {
	t.Helper()
	input := prepareRelease(t, s, day)
	result := s.call("POST", "release/submit", bulkBody(t, input), 200)
	if !strings.Contains(result.Body.String(), "confirmed") {
		t.Fatal(result.Body.String())
	}
	s.call("POST", "release/submit", bulkBody(t, input), 409)
	s.call("POST", "release/resolve", bulkBody(t, input), 409)
}
func TestReleaseSealed(t *testing.T) {
	if !useOfflineFixture(t) {
		t.Skip("requires independent simulator")
	}
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	seedRelease(t, &s, tradeDay)
	w := s.call("GET", "release?day="+tradeDay, "", 200)
	if !strings.Contains(w.Body.String(), `"verified":true`) || !strings.Contains(w.Body.String(), `"available":"999998.98"`) {
		t.Fatal(w.Body.String())
	}
	out := s.call("GET", "release/statement?day="+tradeDay, "", 200)
	if !strings.Contains(out.Body.String(), "1000000.00,99.00,0.02,1.00,999999.98,999998.98") {
		t.Fatal(out.Body.String())
	}
	if _, err := db.Exec(t.Context(), "UPDATE manager_release_statements SET fee=3"); err == nil {
		t.Fatal("snapshot mutable")
	}
	viewer := clientFixture{t: t, r: s.r}
	viewer.signIn("viewer")
	viewer.call("GET", "release/statement?day="+tradeDay, "", 403)
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	s.call("GET", "release/statement?day="+tradeDay, "", 200)
	if _, err := db.Exec(t.Context(), "UPDATE manager_trade_fill_facts SET quantity=2 WHERE source='platform'"); err != nil {
		t.Fatal(err)
	}
	s.call("GET", "release/statement?day="+tradeDay, "", 409)
}
func TestReleaseLostReceipt(t *testing.T) {
	if !useOfflineFixture(t) {
		t.Skip("requires independent simulator")
	}
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	input := prepareRelease(t, &s, tradeDay)
	// Make the local result transaction fail after the independent consumer has
	// committed. No record is invented and the only legal recovery is Resolve.
	if _, err := db.Exec(t.Context(), `ALTER TABLE manager_release_statements ADD CONSTRAINT injected_cut CHECK(false)`); err != nil {
		t.Fatal(err)
	}
	s.call("POST", "release/submit", bulkBody(t, input), 500)
	s.call("POST", "release/submit", bulkBody(t, input), 409)
	s.call("GET", "release/statement?day="+tradeDay, "", 409)
	if _, err := db.Exec(t.Context(), `ALTER TABLE manager_release_statements DROP CONSTRAINT injected_cut`); err != nil {
		t.Fatal(err)
	}
	s.call("POST", "platform/observe", fmt.Sprintf(`{"day":"%s","reason":"查证结果"}`, tradeDay), 200)
	s.call("GET", "release/statement?day="+tradeDay, "", 409)
	s.call("POST", "release/resolve", bulkBody(t, input), 200)
	s.call("GET", "release/statement?day="+tradeDay, "", 200)
	s.call("POST", "release/resolve", bulkBody(t, input), 409)
	var n int
	err := pgx.BeginFunc(t.Context(), db, func(tx pgx.Tx) error {
		return tx.QueryRow(t.Context(), "SELECT count(*) FROM manager_release_statements").Scan(&n)
	})
	if err != nil || n != 1 {
		t.Fatal(n, err)
	}
}

func TestReleaseRevokedReviewer(t *testing.T) {
	if !useOfflineFixture(t) {
		t.Skip("requires independent simulator")
	}
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	input := prepareRelease(t, &s, tradeDay)
	if _, err := db.Exec(t.Context(), "UPDATE manager_users SET enabled=false WHERE username='releasecheck'"); err != nil {
		t.Fatal(err)
	}
	s.call("POST", "release/submit", bulkBody(t, input), 409)
	var ready bool
	if err := db.QueryRow(t.Context(), "SELECT state='approved' AND submitted_at IS NULL FROM manager_release_requests").Scan(&ready); err != nil || !ready {
		t.Fatal(ready, err)
	}
}
