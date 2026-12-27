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
)

// Use the same dedicated schema as the HTTP fixture. The independent
// executable receives no operator credentials and cannot start a listener.
func TestProcessWorker(t *testing.T) {
	binary := os.Getenv("MANAGER_TEST_BINARY")
	if !filepath.IsAbs(binary) {
		t.Skip("provide a built MANAGER_TEST_BINARY")
	}
	db := testDB(t)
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
	ctx, stop := context.WithTimeout(t.Context(), 40*time.Second)
	defer stop()
	create := func(mode string) *exec.Cmd {
		cmd := exec.CommandContext(ctx, binary)
		cmd.Env = []string{"DATABASE_URL=" + dsn, "MANAGER_DATA_PROFILE=demo", "MANAGER_MODE=" + mode, "TZ=UTC"}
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
