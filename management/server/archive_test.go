package main

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5"
)

func TestBusinessArchive(t *testing.T) {
	ctx := t.Context()
	db := testDB(t)
	op := clientFixture{t: t, r: testRouter(t, db)}
	op.signIn("admin")
	dir := filepath.Join(t.TempDir(), "business")
	digest, err := writeArchive(ctx, db, dir)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = writeArchive(ctx, db, dir); err == nil {
		t.Fatal("overwrote snapshot")
	}
	for _, name := range []string{"sessions", "users", "roles", "report_jobs", "offline_permissions"} {
		if _, e := os.Stat(filepath.Join(dir, name+".copy")); !os.IsNotExist(e) {
			t.Fatal(name)
		}
	}
	if _, err = rehearseArchive(ctx, db, dir, strings.Repeat("0", 64)); err == nil {
		t.Fatal("accepted wrong manifest")
	}
	restored, err := rehearseArchive(ctx, db, dir, digest)
	if err != nil {
		t.Fatal(err)
	}
	ns := pgx.Identifier{restored}.Sanitize()
	defer func() {
		if _, e := db.Exec(context.Background(), "DROP SCHEMA "+ns+" CASCADE"); e != nil {
			t.Error(e)
		}
	}()
	var a, b int
	if err = db.QueryRow(ctx, "SELECT (SELECT count(*) FROM manager_accounts),(SELECT count(*) FROM "+ns+".manager_accounts)").Scan(&a, &b); err != nil || a == 0 || a != b {
		t.Fatal(err, a, b)
	}
	if _, err = db.Exec(ctx, "DELETE FROM "+ns+".manager_accounts"); err == nil {
		t.Fatal("archive is writable")
	}
	if err = os.Truncate(filepath.Join(dir, "audit.copy"), 0); err != nil {
		t.Fatal(err)
	}
	if _, err = rehearseArchive(ctx, db, dir, digest); err == nil {
		t.Fatal("truncated file accepted")
	}
	op.call("GET", "me", "", 200)
}
