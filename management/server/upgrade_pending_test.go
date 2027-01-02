package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

// Rehearse recovery of open requests with the previous release's actual SQL,
// API and approval records. No production database or public API is involved.
func TestPendingUpgrade(t *testing.T) {
	prior := os.Getenv("MANAGER_PREVIOUS_BINARY")
	if prior == "" {
		t.Skip("set MANAGER_PREVIOUS_BINARY to the previous offline release")
	}
	if !filepath.IsAbs(prior) {
		t.Fatal("expected an absolute path to the previous release")
	}
	t.Setenv("MANAGER_DATA_PROFILE", "demo")
	db := emptyTestSchema(t, t.Context())
	dsn := fixtureDSN(t, db)
	migrate := exec.CommandContext(t.Context(), prior)
	migrate.Env = fixtureProcessEnv(dsn, "MANAGER_MODE=migrate")
	if err := migrate.Run(); err != nil {
		t.Fatal("previous migration", err)
	}
	var version int
	if err := db.QueryRow(t.Context(), "SELECT version FROM manager_installation WHERE singleton").Scan(&version); err != nil || version < 10 || version > schemaVersion {
		t.Fatal("unsupported previous schema", version, err)
	}
	t.Logf("upgrading %d to %d", version, schemaVersion)
	if _, err := db.Exec(t.Context(), "INSERT INTO manager_account_traders(account_id,trader) VALUES ('8001001','SIM10')"); err != nil {
		t.Fatal(err)
	}
	candidate := os.Getenv("MANAGER_TEST_BINARY")
	t.Setenv("MANAGER_TEST_BINARY", prior)
	old, stop := splitProcess(t, dsn, "api")
	f := fundOperators(t, db, old)
	a, b := &f.admin, &f.reviewer
	const devices = "mandates/devices"
	const mac = "02:12:34:56:78:AB"
	view := func() deviceView {
		t.Helper()
		return decodePortfolio[deviceView](t, a.call("GET", devices+"?trader=SIM10", "", 200))
	}
	if !view().Current.Restricted {
		t.Fatal("missing default MAC restriction")
	}
	a.call("POST", devices, `{"trader":"SIM10","window":{},"version":0,"restricted":true,"addresses":["`+mac+`"],"keys":[],"reason":"测试终端"}`, 200)
	policy := view().Pending
	if policy == nil {
		t.Fatal("missing policy application")
	}
	in := fundPreview(a, fundInput{ClientID: "upgrade-sim1", Account: "8001001", Currency: "CNY", Kind: "transfer", Amount: "200", Peer: "8001002", Reason: "升级核账"}, "200.00")
	req := fundSend(a, in)
	stop()
	if t.Failed() {
		return
	}
	for i := 0; i < 2; i++ {
		if err := initialize(t.Context(), db); err != nil {
			t.Fatal("candidate migration", err)
		}
	}
	t.Setenv("MANAGER_TEST_BINARY", candidate)
	current, finish := splitProcess(t, dsn, "api")
	defer finish()
	a.r, b.r = current, current
	a.signIn("admin")
	b.signInWith("operator01", accessPassword+"-changed")
	v := view()
	if !v.Current.Restricted || len(v.Current.Addresses) != 0 || v.Pending == nil || v.Pending.Version != policy.Version {
		t.Fatal("pending login policy lost or activated")
	}
	review := fundJSON(a, map[string]any{"trader": "SIM10", "version": policy.Version, "decision": "approved", "reason": "独立复核"})
	a.call("POST", devices, review, 403)
	// The migrated funds reviewer must not acquire device permissions.
	b.call("POST", devices, review, 403)
	a.call("PUT", "access/roles", `{"name":"资金复核","permissions":["accounts.read","funds.read","mandates.read","review"],"version":1,"reason":"独立复核交易员设备"}`, 200)
	b.signInWith("operator01", accessPassword+"-changed")
	b.call("POST", devices, review, 200)
	v = view()
	if v.Pending != nil || !v.Current.Restricted || len(v.Current.Addresses) != 1 || v.Current.Addresses[0] != mac {
		t.Fatal("approved MAC list changed")
	}
	if replay := fundSend(a, in); replay.ID != req.ID || replay.State != "pending" {
		t.Fatal("transfer request changed")
	}
	if fundBooks(a, in.Account, in.Currency, 1)[0].Held != "200.00" {
		t.Fatal("transfer hold changed")
	}
	fundReview(a, req.ID, "approve", 403)
	for i := 0; i < 2; i++ {
		fundReview(b, req.ID, "approve", 200)
	}
	debit, credit := fundBooks(a, in.Account, in.Currency, 1)[0], fundBooks(a, in.Peer, in.Currency, 1)[0]
	if debit.Held != "0.00" || debit.Balance != "2855190.01" || credit.Equity != "1982800.00" {
		t.Fatal("unexpected transfer after upgrade")
	}
	var ok bool
	if err := db.QueryRow(t.Context(), `SELECT count(*)=3 AND count(*) FILTER(WHERE event='hold')=1
 AND count(*) FILTER(WHERE event='post')=2 AND sum(delta)=0 AND sum(held_delta)=0
 FROM manager_fund_ledger WHERE request_id=$1::text::bigint`, req.ID).Scan(&ok); err != nil || !ok {
		t.Fatal("ledger mismatch", err)
	}
}
