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

func TestBusinessArchiveCounterEvidence(t *testing.T) {
	ctx := t.Context()
	src, dst := testDB(t), testDB(t)
	_, err := src.Exec(ctx, `
 INSERT INTO manager_counter_accounts VALUES ('ARCH','CTP','demo','private','000123','mock','','','private-key-ref',false,1);
 INSERT INTO manager_trade_links SELECT 'run1','original',id FROM manager_accounts ORDER BY id LIMIT 1;
 INSERT INTO manager_counter_statements(counter,day,basis,details,totals,splits,author,reason)
 VALUES ('ARCH','2026-12-25','{}','[]','{"fee":"1.20"}','[]','maker','check');
 INSERT INTO manager_close_checks(day,counter,previous,snapshot,evidence,author,reviewer,reason)
 VALUES ('2026-12-25','ARCH','','snapshot1','{"lots":3}','maker','checker','review');
 INSERT INTO manager_portfolio_funds SELECT account_id,currency,2,100,10 FROM manager_fund_balances LIMIT 1;
 INSERT INTO manager_portfolio(stream,market,account_id,contract,product,currency,allocation,creator,reason)
 SELECT 'PF-900','CFFEX',account_id,'IF2701','IF',currency,10,'maker','test' FROM manager_portfolio_funds LIMIT 1;
 INSERT INTO manager_close_routes SELECT stream,account_id,'ARCH','CTP','demo','000123' FROM manager_portfolio WHERE stream='PF-900';`)
	if err != nil {
		t.Fatal(err)
	}
	dir := filepath.Join(t.TempDir(), "close")
	digest, err := writeArchive(ctx, src, dir)
	if err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"counter_accounts", "account_routes", "trader_login_policy", "mfa", "mfa_key"} {
		if _, e := os.Stat(filepath.Join(dir, name+".copy")); !os.IsNotExist(e) {
			t.Fatal(name)
		}
	}
	restored, err := rehearseArchive(ctx, dst, dir, digest)
	if err != nil {
		t.Fatal(err)
	}
	ns := pgx.Identifier{restored}.Sanitize()
	defer dst.Exec(context.Background(), "DROP SCHEMA "+ns+" CASCADE")
	var ok bool
	err = dst.QueryRow(ctx, strings.ReplaceAll(`SELECT EXISTS(SELECT FROM @close_routes r
 JOIN @counter_statements s USING(counter) JOIN @close_checks c USING(counter,day)
 WHERE r.stream='PF-900' AND r.external='000123' AND s.totals->>'fee'='1.20'
 AND c.reviewer='checker' AND c.snapshot='snapshot1' AND c.evidence->>'lots'='3')
 AND EXISTS(SELECT FROM @trade_links WHERE run='run1' AND original='original')`, "@", ns+".manager_")).Scan(&ok)
	if err != nil || !ok {
		t.Fatal(ok, err)
	}
	if _, err = dst.Exec(ctx, "DELETE FROM "+ns+".manager_close_checks"); err == nil {
		t.Fatal("writable checks")
	}
	if err = os.Truncate(filepath.Join(dir, "close_checks.copy"), 0); err != nil {
		t.Fatal(err)
	}
	if _, err = rehearseArchive(ctx, dst, dir, digest); err == nil {
		t.Fatal("lost review accepted")
	}
}

func TestBusinessArchiveV6(t *testing.T) {
	ctx := t.Context()
	src, dst := testDB(t), testDB(t)
	dir := filepath.Join(t.TempDir(), "v6")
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
	m.Files = m.Files[:len(strings.Fields(v6ArchiveTables))]
	save := func() string {
		t.Helper()
		data, e := json.Marshal(m)
		if e != nil {
			t.Fatal(e)
		}
		if e = os.WriteFile(path, data, 0600); e != nil {
			t.Fatal(e)
		}
		return checksum(data)
	}
	if _, err = rehearseArchive(ctx, dst, dir, save()); err == nil {
		t.Fatal("v7 accepted incomplete list")
	}
	m.Format = "manager-business-v6-copy1"
	restored, err := rehearseArchive(ctx, dst, dir, save())
	if err != nil {
		t.Fatal(err)
	}
	ns := pgx.Identifier{restored}.Sanitize()
	defer dst.Exec(context.Background(), "DROP SCHEMA "+ns+" CASCADE")
	var ok bool
	if err = dst.QueryRow(ctx, "SELECT to_regclass($1) IS NOT NULL AND to_regclass($2) IS NULL", restored+".manager_price_reviews", restored+".manager_close_checks").Scan(&ok); err != nil || !ok {
		t.Fatal(ok, err)
	}
}
