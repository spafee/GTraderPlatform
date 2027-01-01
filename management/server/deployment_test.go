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

// No bridge socket or external endpoint. Only the two children created in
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
	first := start("manager_primary_test")
	wait("manager_primary_test")
	second := start("manager_standby_test")
	time.Sleep(1500 * time.Millisecond)
	wait("manager_primary_test")
	if err := first.Process.Kill(); err != nil {
		t.Fatal(err)
	}
	if first.Wait() == nil {
		t.Fatal("expected interrupted child")
	}
	wait("manager_standby_test")
	if err := second.Process.Signal(os.Interrupt); err != nil {
		t.Fatal(err)
	}
	if err := second.Wait(); err != nil {
		t.Fatal(err)
	}
}
