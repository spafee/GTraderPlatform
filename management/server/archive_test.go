package main

import (
	"context"
	"encoding/json"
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

// Upgrade paths can append setting after reviewed_at. Restore to a different
// physical layout and verify business fields, request linkage and immutability.
func TestBusinessArchiveReviewOrder(t *testing.T) {
	ctx := t.Context()
	src, dst := testDB(t), testDB(t)
	c := clientFixture{t: t, r: testRouter(t, src)}
	c.signIn("admin")
	req := refSave(&c, "price", 1, `{"contract":"IF2701","day":"2026-12-25","prevclose":"3999.8","prevsettle":"4000.0","settlement":"4004.2"}`, 200).Header().Get("X-Request-ID")
	rule := c.call("POST", "policy/market-lots", `{"market":"CFFEX","day":"2026-12-01","draft":1,"reason":"独立审批"}`, 200).Header().Get("X-Request-ID")
	if req == "" || rule == "" {
		t.Fatal("missing request IDs")
	}
	if _, err := dst.Exec(ctx, `ALTER TABLE manager_market_rules DROP COLUMN setting CASCADE;ALTER TABLE manager_market_rules ADD COLUMN setting text`); err != nil {
		t.Fatal(err)
	}
	dir := filepath.Join(t.TempDir(), "review")
	hash, err := writeArchive(ctx, src, dir)
	if err != nil {
		t.Fatal(err)
	}
	schema, err := rehearseArchive(ctx, dst, dir, hash)
	if err != nil {
		t.Fatal(err)
	}
	ns := pgx.Identifier{schema}.Sanitize()
	defer dst.Exec(context.Background(), "DROP SCHEMA "+ns+" CASCADE")
	var ok bool
	err = dst.QueryRow(ctx, strings.ReplaceAll(`SELECT EXISTS(SELECT FROM @manager_market_rules WHERE market='CFFEX' AND setting='maxLots' AND apply_request=$1 AND reason='独立审批')
 AND EXISTS(SELECT FROM @manager_price_reviews r JOIN @manager_ops_priceinput p USING(contract,day)
 JOIN @manager_audit a ON a.request_id=r.apply_request WHERE r.apply_request=$2 AND r.settlement=4004.2 AND p.settlement=r.settlement AND r.state='pending')`, "@", ns+"."), rule, req).Scan(&ok)
	if err != nil || !ok {
		t.Fatal(ok, err)
	}
	if _, err = dst.Exec(ctx, "TRUNCATE "+ns+".manager_price_reviews"); err == nil {
		t.Fatal("review history writable")
	}
	if _, err = restoreProjection(archiveFile{Columns: []string{"id", "id"}}, archiveFormat, []string{"id", "day"}, nil); err == nil {
		t.Fatal("duplicate column accepted")
	}
}

// The deployed schema 10 wrote v5 binary rows before three tail columns
// were added. Keep the six-column v4 inspection test separate.
func TestBusinessArchiveV5(t *testing.T) {
	ctx := t.Context()
	src, dst := testDB(t), testDB(t)
	if _, err := src.Exec(ctx, `ALTER TABLE manager_accounts DROP COLUMN allocation_versions;
 ALTER TABLE manager_ops_contract DROP COLUMN lasttrade;
 ALTER TABLE manager_risk_cases DROP COLUMN restore_id CASCADE`); err != nil {
		t.Fatal(err)
	}
	dir := filepath.Join(t.TempDir(), "v5")
	if _, err := writeArchive(ctx, src, dir); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(dir, "manifest.json")
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var m archiveManifest
	if err = json.Unmarshal(raw, &m); err != nil {
		t.Fatal(err)
	}
	m.Format = previousArchiveFormat
	m.Files = m.Files[:len(strings.Fields(oldArchiveTables))]
	for i := range m.Files {
		m.Files[i].Columns = nil
	}
	raw, err = json.Marshal(m)
	if err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(path, raw, 0600); err != nil {
		t.Fatal(err)
	}
	restored, err := rehearseArchive(ctx, dst, dir, checksum(raw))
	if err != nil {
		t.Fatal(err)
	}
	ns := pgx.Identifier{restored}.Sanitize()
	defer dst.Exec(context.Background(), "DROP SCHEMA "+ns+" CASCADE")
	var ok bool
	if err = dst.QueryRow(ctx, "SELECT EXISTS(SELECT FROM "+ns+".manager_accounts) AND EXISTS(SELECT FROM "+ns+".manager_ops_contract) AND to_regclass($1) IS NULL", restored+".manager_price_reviews").Scan(&ok); err != nil || !ok {
		t.Fatal(ok, err)
	}
}
