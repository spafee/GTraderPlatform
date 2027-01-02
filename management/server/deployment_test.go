package main

import (
	"archive/zip"
	"bytes"
	"context"
	"encoding/json"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
	"github.com/xuri/excelize/v2"
)

// Use the same dedicated schema as the HTTP fixture. The independent
// executable receives no operator credentials and cannot start a listener.
func workerFixture(t *testing.T) (*pgxpool.Pool, string, string) {
	t.Helper()
	binary := os.Getenv("MANAGER_TEST_BINARY")
	if !filepath.IsAbs(binary) {
		t.Skip("provide a built MANAGER_TEST_BINARY")
	}
	db := testDB(t)
	return db, binary, fixtureDSN(t, db)
}
func fixtureDSN(t *testing.T, db *pgxpool.Pool) string {
	t.Helper()
	schema := db.Config().ConnConfig.RuntimeParams["search_path"]
	if !regexp.MustCompile(`^[a-z0-9_]+$`).MatchString(schema) || schema == "public" {
		t.Fatal("expected a private schema")
	}
	dsn := os.Getenv("TEST_DATABASE_URL")
	if strings.HasPrefix(dsn, "postgres:") || strings.HasPrefix(dsn, "postgresql:") {
		u, err := url.Parse(dsn)
		if err != nil {
			t.Fatal("test URL")
		}
		q := u.Query()
		q.Set("search_path", schema)
		u.RawQuery = q.Encode()
		dsn = u.String()
	} else {
		dsn += " search_path=" + schema
	}
	return dsn
}

// Keep the same PostgreSQL authentication as the private fixture when
// credentials aren't embedded in the DSN. Never inherit operator settings.
func fixtureProcessEnv(dsn string, settings ...string) []string {
	env := []string{"DATABASE_URL=" + dsn, "MANAGER_DATA_PROFILE=demo", "TZ=UTC"}
	for _, key := range []string{"PGPASSWORD", "PGPASSFILE"} {
		if v, ok := os.LookupEnv(key); ok {
			env = append(env, key+"="+v)
		}
	}
	return append(env, settings...)
}

func TestProcessWorker(t *testing.T) {
	db, binary, dsn := workerFixture(t)
	ctx, stop := context.WithTimeout(t.Context(), 40*time.Second)
	defer stop()
	create := func(mode string) *exec.Cmd {
		cmd := exec.CommandContext(ctx, binary)
		cmd.Env = fixtureProcessEnv(dsn, "MANAGER_MODE="+mode)
		cmd.Stderr = os.Stderr
		return cmd
	}
	if err := create("migrate").Run(); err != nil {
		t.Fatal(err)
	}
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	q := reportQuery{Kind: "daily", From: "2026-12-24", To: "2026-12-25", Period: "day", Groups: []string{"period", "account", "currency"}}
	result := readReport(&c, q)
	if result.Total < 1 {
		t.Fatal("missing input")
	}
	w := c.call("POST", "reports/jobs", bulkBody(t, map[string]any{"query": q, "revision": result.Revision}), 200)
	var job reportJob
	if err := json.Unmarshal(w.Body.Bytes(), &job); err != nil || job.ID == "" {
		t.Fatal(err)
	}
	worker := create("worker")
	if err := worker.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() {
		_ = worker.Process.Signal(os.Interrupt)
		if err := worker.Wait(); err != nil {
			t.Error(err)
		}
	}()
	var state string
	for ctx.Err() == nil {
		if err := db.QueryRow(ctx, "SELECT state FROM manager_report_jobs WHERE id=$1", job.ID).Scan(&state); err != nil {
			t.Fatal(err)
		}
		if state == "ready" || state == "failed" {
			break
		}
		time.Sleep(150 * time.Millisecond)
	}
	if state != "ready" {
		t.Fatalf("worker state %q", state)
	}
	file := c.call("GET", "reports/jobs/"+job.ID+"/download", "", 200)
	if _, err := zip.NewReader(bytes.NewReader(file.Body.Bytes()), int64(file.Body.Len())); err != nil {
		t.Fatal(err)
	}
}

// No bridge socket or external endpoint. Only the children created in
// this test can hold the leadership keys for this unique temporary schema.
func TestProcessStandbyHandoff(t *testing.T) {
	db, binary, dsn := workerFixture(t)
	ctx, stop := context.WithTimeout(t.Context(), 35*time.Second)
	defer stop()
	start := func(name string) *exec.Cmd {
		cmd := exec.CommandContext(ctx, binary)
		cmd.Env = fixtureProcessEnv(dsn, "MANAGER_MODE=worker", "PGAPPNAME="+name)
		cmd.Stderr = os.Stderr
		if err := cmd.Start(); err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() {
			if cmd.ProcessState == nil {
				_ = cmd.Process.Signal(os.Interrupt)
				_ = cmd.Wait()
			}
		})
		return cmd
	}
	wait := func(name string) {
		for ctx.Err() == nil {
			var n int
			err := db.QueryRow(ctx, `SELECT count(*) FROM pg_locks l JOIN pg_stat_activity a USING(pid)
 WHERE l.locktype='advisory' AND l.granted AND l.classid=197716 AND a.application_name=$1 AND l.objid IN
 (SELECT hashtext(current_schema()||'/'||x)::oid FROM unnest(ARRAY['control','analytics','settlement']) x)`, name).Scan(&n)
			if err != nil {
				t.Fatal(err)
			}
			if n == 3 {
				return
			}
			time.Sleep(100 * time.Millisecond)
		}
		t.Fatal("leadership not established", name)
	}
	// Hold only the two acknowledged rows in this disposable schema. The
	// production worker uses SKIP LOCKED, so neither job can finish before
	// its fault. Never block unrelated report jobs on a database-wide lock.
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	type pending struct {
		id      string
		want    reportResult
		release func()
	}
	queue := func(day string) pending {
		t.Helper()
		q := reportQuery{Kind: "daily", From: day, To: day, Period: "day", Groups: []string{"period", "account", "currency"}}
		want := readReport(&c, q)
		if want.Total == 0 || len(want.Items) != want.Total {
			t.Fatal("expected one complete page", want.Total)
		}
		w := c.call("POST", "reports/jobs", bulkBody(t, map[string]any{"query": q, "revision": want.Revision}), 200)
		item := decodePortfolio[reportJob](t, w)
		tx, err := db.Begin(ctx)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { _ = tx.Rollback(context.Background()) })
		var state string
		if err := tx.QueryRow(ctx, "SELECT state FROM manager_report_jobs WHERE id=$1 FOR UPDATE", item.ID).Scan(&state); err != nil || state != "queued" {
			t.Fatal(state, err)
		}
		return pending{item.ID, want, func() {
			if err := tx.Rollback(ctx); err != nil {
				t.Fatal(err)
			}
		}}
	}
	one, two := queue("2026-12-24"), queue("2026-12-25")
	crash := func(cmd *exec.Cmd) time.Time {
		t.Helper()
		at := time.Now()
		if err := cmd.Process.Kill(); err != nil {
			t.Fatal(err)
		}
		if cmd.Wait() == nil {
			t.Fatal("expected interrupted test child")
		}
		return at
	}
	verify := func(job pending, stage string, at time.Time, name string) {
		t.Helper()
		wait(name)
		elected := time.Since(at)
		for {
			var state string
			if err := db.QueryRow(ctx, "SELECT state FROM manager_report_jobs WHERE id=$1", job.id).Scan(&state); err != nil {
				t.Fatal(err)
			}
			if state == "ready" {
				break
			}
			if state != "queued" && state != "running" {
				t.Fatal(job.id, state)
			}
			time.Sleep(50 * time.Millisecond)
		}
		file := c.call("GET", "reports/jobs/"+job.id+"/download", "", 200)
		elapsed := time.Since(at)
		book, err := excelize.OpenReader(file.Body)
		if err != nil {
			t.Fatal(err)
		}
		defer book.Close()
		rows, err := book.GetRows("统计结果")
		if err != nil || len(rows) != 1+job.want.Total {
			t.Fatal(err, len(rows), job.want.Total)
		}
		for i, item := range job.want.Items {
			for j, col := range job.want.Columns {
				got := ""
				if j < len(rows[i+1]) {
					got = rows[i+1][j]
				}
				if got != item[col.Key] {
					t.Fatalf("job %s row %d column %s: %q != %q", job.id, i, col.Key, got, item[col.Key])
				}
			}
		}
		var n int
		if err := db.QueryRow(ctx, "SELECT count(*) FROM manager_audit WHERE action='生成报表' AND target=$1", job.id).Scan(&n); err != nil || n != 1 {
			t.Fatal(job.id, n, err)
		}
		t.Logf("recovery=%s leadership=%v download=%v verified_rows=%d generations=%d", stage, elected, elapsed, job.want.Total, n)
	}
	first := start("manager_primary_test")
	wait("manager_primary_test")
	second := start("manager_standby_test")
	time.Sleep(1500 * time.Millisecond)
	wait("manager_primary_test")
	at := crash(first)
	one.release()
	verify(one, "standby", at, "manager_standby_test")
	at = crash(second)
	two.release()
	replacement := start("manager_replacement_test")
	verify(two, "replacement", at, "manager_replacement_test")
	if err := replacement.Process.Signal(os.Interrupt); err != nil {
		t.Fatal(err)
	}
	if err := replacement.Wait(); err != nil {
		t.Fatal(err)
	}
	// After both failures, both results remain accessible with exactly one generation each.
	if jobs := jobsFor(&c); len(jobs) != 2 || jobs[0].ID != two.id || jobs[1].ID != one.id || jobs[0].State != "ready" || jobs[1].State != "ready" {
		t.Fatal(jobs)
	}
	c.call("GET", "reports/jobs/"+one.id+"/download", "", 200)
	var n int
	if err := db.QueryRow(ctx, "SELECT count(*) FROM manager_audit WHERE action='生成报表'").Scan(&n); err != nil || n != 2 {
		t.Fatal(n, err)
	}
}
