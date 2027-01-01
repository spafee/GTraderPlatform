package main

import (
	"bytes"
	"context"
	"encoding/json"
	"maps"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

func TestInspectionTotals(t *testing.T) {
	var totals inspectionTotals
	row := map[string]string{"kind": "funds", "term": "1", "cut": "42", "day": "20261224", "generation": "7", "receipt": "confirmed", "working": "2", "filled": "50"}
	if !totals.add(row) {
		t.Fatal("confirmed segment")
	}
	for key, bad := range map[string]string{"kind": "end", "day": "20261225", "cut": "41", "receipt": "unknown", "generation": "8", "term": "3", "working": "18446744073709551615", "filled": "-1"} {
		copy, changed := totals, maps.Clone(row)
		changed[key] = bad
		if copy.add(changed) {
			t.Fatal("accepted inconsistent detail", key)
		}
	}
	// A missing closing proof is independent of the receipt status.
	legacy := map[string]string{"kind": "end", "segments": "1", "confirmed": "1", "frozen": "1"}
	if out, err := totals.validate(legacy); err != nil || out != nil {
		t.Fatal("legacy projection", out, err)
	}
	row["term"], row["generation"], row["receipt"], row["filled"] = "2", "8", "unknown", "5"
	if !totals.add(row) {
		t.Fatal("unknown segment")
	}
	row["term"], row["generation"], row["receipt"], row["filled"] = "3", "9", "conflict", "6"
	for _, kind := range []string{"funds", "order", "fill", "effective", "effective"} {
		row["kind"] = kind
		if !totals.add(row) {
			t.Fatal(kind)
		}
	}
	end := map[string]string{"kind": "end", "basis": "segment_projection", "segments": "3", "orders": "1", "fills": "2", "confirmed": "1", "unknown": "1", "conflicts": "1", "frozen_lots": "6", "unsettled_lots": "11", "frozen": "1"}
	if got, err := totals.validate(end); err != nil || !maps.Equal(got, end) {
		t.Fatal(got, err)
	}
	for key := range end {
		changed := maps.Clone(end)
		delete(changed, key)
		if _, err := totals.validate(changed); err == nil {
			t.Fatal("accepted missing", key)
		}
		changed[key] = "0"
		if _, err := totals.validate(changed); err == nil {
			t.Fatal("accepted altered", key)
		}
	}
}

func TestInspectionUpgrade(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	if _, err := db.Exec(ctx, `UPDATE manager_installation SET version=4;
        ALTER TABLE manager_v2_checks DROP COLUMN summary;
        INSERT INTO manager_v2_checks(run,observed,segments,confirmed,frozen) VALUES('old',23,3,2,true)`); err != nil {
		t.Fatal(err)
	}
	// Model a real v4 archive while the checks table still has six columns.
	dir := filepath.Join(t.TempDir(), "legacy")
	if _, err := writeArchive(ctx, db, dir); err != nil {
		t.Fatal(err)
	}
	manifest := filepath.Join(dir, "manifest.json")
	b, err := os.ReadFile(manifest)
	if err != nil {
		t.Fatal(err)
	}
	var m archiveManifest
	if err = json.Unmarshal(b, &m); err != nil {
		t.Fatal(err)
	}
	m.Format = legacyArchiveFormat
	m.Files = m.Files[:len(strings.Fields(oldArchiveTables))]
	for i := range m.Files {
		m.Files[i].Columns = nil
	}
	b, err = json.Marshal(m)
	if err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(manifest, b, 0600); err != nil {
		t.Fatal(err)
	}
	if verifyProfile(ctx, db, "demo") == nil {
		t.Fatal("v4 accepted without migration")
	}
	for range 2 {
		if err := initialize(ctx, db); err != nil {
			t.Fatal(err)
		}
		var saved bool
		if err := db.QueryRow(ctx, `SELECT summary IS NULL AND observed=23 AND segments=3 AND confirmed=2 AND frozen FROM manager_v2_checks WHERE run='old'`).Scan(&saved); err != nil || !saved {
			t.Fatal("v4 check changed", err)
		}
	}
	restored, err := rehearseArchive(ctx, db, dir, checksum(b))
	if err != nil {
		t.Fatal(err)
	}
	ns := pgx.Identifier{restored}.Sanitize()
	defer db.Exec(context.Background(), "DROP SCHEMA "+ns+" CASCADE")
	var preserved bool
	if err := db.QueryRow(ctx, "SELECT segments=3 AND confirmed=2 AND frozen FROM "+ns+".manager_v2_checks WHERE run='old'").Scan(&preserved); err != nil || !preserved {
		t.Fatal("legacy archive", err)
	}
}

func TestInspectionReceiptAndRollback(t *testing.T) {
	fixture, bin, scenario := os.Getenv("MANAGER_TEST_FIXTURE"), os.Getenv("MANAGER_INSPECT_BINARY"), os.Getenv("MANAGER_INSPECT_SCENARIO")
	if fixture == "" || bin == "" || scenario == "" {
		t.Skip("requires continuous fixture and inspector")
	}
	ctx, db := t.Context(), testDB(t)
	root := t.TempDir()
	run := filepath.Join(root, "run")
	if output, err := exec.CommandContext(ctx, fixture, "--run", run, scenario).CombinedOutput(); err != nil {
		t.Fatal(err, string(output))
	}
	t.Setenv("MANAGER_OBSERVATION_RUN", "check")
	t.Setenv("MANAGER_OBSERVATION_DIR", filepath.Join(run, "telemetry"))
	receipt, saved := filepath.Join(run, "warm", "4", "committed"), filepath.Join(root, "saved")
	if err := os.Rename(receipt, saved); err != nil {
		t.Fatal(err)
	}
	check := func(confirmed int, lots string, frozen bool) time.Time {
		t.Helper()
		var at time.Time
		err := db.QueryRow(ctx, `SELECT captured_at FROM manager_v2_checks WHERE run='check' AND confirmed=$1 AND summary->>'unsettled_lots'=$2 AND frozen=$3
          AND (SELECT count(*) FROM manager_v2_proofs WHERE run='check' AND kind='order')=320`, confirmed, lots, frozen).Scan(&at)
		if err != nil {
			t.Fatal(err)
		}
		return at
	}
	if err := inspectRun(ctx, db); err != nil {
		t.Fatal(err)
	}
	check(3, "160", true)
	if err := os.Rename(saved, receipt); err != nil {
		t.Fatal(err)
	}
	if err := inspectRun(ctx, db); err != nil {
		t.Fatal(err)
	}
	at := check(4, "0", false)
	records, err := exec.CommandContext(ctx, bin, run, scenario).Output()
	if err != nil {
		t.Fatal(err)
	}
	idx := bytes.LastIndex(records, []byte(`{"kind":"end"`))
	if idx < 0 {
		t.Fatal("missing end")
	}
	replay := filepath.Join(root, "reader")
	if err := os.WriteFile(replay, []byte("#!/bin/sh\nexec /bin/cat \"$0.data\"\n"), 0700); err != nil {
		t.Fatal(err)
	}
	t.Setenv("MANAGER_INSPECT_BINARY", replay)
	second := bytes.IndexByte(records, '\n') + 1
	third := second + bytes.IndexByte(records[second:], '\n') + 1
	if !bytes.Contains(records[second:third], []byte(`"kind":"funds"`)) {
		t.Fatal("expected second account")
	}
	if err := os.WriteFile(replay+".data", append(records[:second:second], records[third:]...), 0600); err != nil {
		t.Fatal(err)
	}
	t.Setenv("MANAGER_OBSERVATION_RUN", "incomplete")
	if err := inspectRun(ctx, db); err == nil {
		t.Fatal("accepted account without funding evidence")
	}
	t.Setenv("MANAGER_OBSERVATION_RUN", "check")
	last := bytes.LastIndex(records[:idx-1], []byte("\n")) + 1
	for _, end := range [][]byte{
		records[last:], // same cut, extra detail after the original prefix
		bytes.Replace(records[idx:], []byte(`"orders":"320"`), []byte(`"orders":"319"`), 1),
		[]byte(`{"kind":"end","segments":"4","confirmed":"4","frozen":"0"}`),
	} {
		if err := os.WriteFile(replay+".data", append(records[:idx:idx], end...), 0600); err != nil {
			t.Fatal(err)
		}
		if err := inspectRun(ctx, db); err == nil || !check(4, "0", false).Equal(at) {
			t.Fatal("changed verified snapshot on inconsistent or legacy end", err)
		}
	}
}
