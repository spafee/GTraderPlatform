package main

import (
	"strings"
	"testing"
)

func TestEmptyProfile(t *testing.T) {
	t.Setenv("MANAGER_DATA_PROFILE", "")
	db := profileDB(t)
	ctx := t.Context()
	for _, mode := range []string{"empty", "demo", "unknown", "empty"} {
		t.Setenv("MANAGER_DATA_PROFILE", mode)
		if err := initialize(ctx, db); (err == nil) != (mode == "empty") {
			t.Fatal(mode, err)
		}
		if err := verifyProfile(ctx, db, "empty"); err != nil {
			t.Fatal(err)
		}
		for _, table := range []string{"accounts", "history", "account_groups", "ops_contract", "ops_exchange", "ops_fx", "ops_calendar", "fund_balances", "trade_cuts", "trade_order_facts", "trade_fill_facts", "risk_marks", "roll_state", "roll_parameters", "roll_calendar", "account_terminals"} {
			var count int
			if err := db.QueryRow(ctx, "SELECT count(*) FROM manager_"+table).Scan(&count); err != nil || count != 0 {
				t.Fatal(table, count, err)
			}
		}
	}
	if verifyProfile(ctx, db, "demo") == nil {
		t.Fatal("demo worker admitted")
	}
}
func TestDemoProfile(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	t.Setenv("MANAGER_DATA_PROFILE", "empty")
	if initialize(ctx, db) == nil || verifyProfile(ctx, db, "empty") == nil {
		t.Fatal("demo reused as clean")
	}
	var count int
	if err := db.QueryRow(ctx, "SELECT count(*) FROM manager_accounts").Scan(&count); err != nil || count != 12 {
		t.Fatal(count, err)
	}
}

func TestProfileGuards(t *testing.T) {
	t.Setenv("MANAGER_DATA_PROFILE", "")
	for _, mode := range []string{"api", "trader", "worker", "settlement", ""} {
		t.Setenv("MANAGER_MODE", mode)
		if err := run(); err == nil || !strings.Contains(err.Error(), "migration only") {
			t.Fatal(mode, err)
		}
	}
	db := profileDB(t)
	ctx := t.Context()
	if _, err := db.Exec(ctx, "UPDATE manager_installation SET version=999"); err != nil {
		t.Fatal(err)
	}
	if initialize(ctx, db) == nil || verifyProfile(ctx, db, "empty") == nil {
		t.Fatal("future schema accepted")
	}
	if _, err := db.Exec(ctx, "DROP TABLE manager_installation"); err != nil {
		t.Fatal(err)
	}
	if initialize(ctx, db) == nil {
		t.Fatal("unmarked legacy database accepted")
	}
}

// A migration must never infer a prior allocation chain from balances.
func TestAllocationVersionUpgrade(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	if _, err := db.Exec(ctx, `ALTER TABLE manager_accounts DROP COLUMN allocation_versions;
 UPDATE manager_installation SET version=14;
 UPDATE manager_accounts SET version=version+4`); err != nil {
		t.Fatal(err)
	}
	for range 2 {
		if err := initialize(ctx, db); err != nil {
			t.Fatal(err)
		}
		var n int
		if err := db.QueryRow(ctx, "SELECT count(*) FROM manager_accounts WHERE isempty(allocation_versions) AND version>=5").Scan(&n); err != nil || n != 12 {
			t.Fatal(n, err)
		}
	}
}
