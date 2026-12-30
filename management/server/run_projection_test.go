package main

import (
	"encoding/json"
	"fmt"
	"github.com/gin-gonic/gin"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func TestRuntimeProjection(t *testing.T) {
	t.Setenv("MANAGER_DATA_PROFILE", "runtime")
	t.Setenv("MANAGER_OBSERVATION_RUN", "sample")
	t.Setenv("MANAGER_OBSERVATION_DIR", t.TempDir())
	db := profileDB(t)
	if verifyProfile(t.Context(), db, "demo") == nil {
		t.Fatal("demo allowed")
	}
	var n int
	if err := db.QueryRow(t.Context(), "SELECT count(*) FROM manager_accounts").Scan(&n); err != nil || n != 0 {
		t.Fatal(n, err)
	}
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	s.call("GET", "accounts", "", 404)
	s.call("GET", "run/records", "", 409)
	_, err := db.Exec(t.Context(), `INSERT INTO manager_v2_checks(run,observed,segments,confirmed,frozen) VALUES('sample',2,2,1,true);
 INSERT INTO manager_v2_proofs(run,line,day,account,kind,body,comparison) VALUES
 ('sample',1,'2026-12-25','77','funds','{"account":"77","term":"1"}','independent'),
 ('sample',2,'2026-12-25','88','funds','{"account":"88","term":"1"}','independent'),
 ('other',3,'2026-12-25','99','funds','{"account":"99","term":"1"}','independent')`)
	if err != nil {
		t.Fatal(err)
	}
	if b := s.call("GET", "run/accounts?q=77", "", 200).Body.String(); !strings.Contains(b, "77") || strings.Contains(b, "88") {
		t.Fatal(b)
	}
	s.call("GET", "run/records?kind=unknown", "", 400)
	s.call("GET", "run/records?cut=old", "", 409)
	for _, ids := range [][]string{nil, {"77"}} {
		w := httptest.NewRecorder()
		c, _ := gin.CreateTestContext(w)
		c.Request = httptest.NewRequest("GET", "/api/run/records", nil)
		c.Set("principal", principal{Accounts: ids})
		accounts{db}.runRecords(c)
		b := w.Body.String()
		if w.Code != 200 || strings.Contains(b, `"88"`) || strings.Contains(b, `"99"`) || strings.Contains(b, `"77"`) != (ids != nil) {
			t.Fatal(b)
		}
	}
}

// The same process used by the deployed continuous simulation produces the
// source. No JSON fixtures or SQL seed rows participate in this test.
func TestRunProjectionFromProcess(t *testing.T) {
	fixture, scenario := os.Getenv("MANAGER_TEST_FIXTURE"), os.Getenv("MANAGER_INSPECT_SCENARIO")
	if fixture == "" || scenario == "" || os.Getenv("MANAGER_INSPECT_BINARY") == "" {
		t.Skip("requires continuous process and independent reader")
	}
	dir := filepath.Join(t.TempDir(), "run")
	t.Setenv("MANAGER_DATA_PROFILE", "runtime")
	t.Setenv("MANAGER_OBSERVATION_RUN", "verified")
	t.Setenv("MANAGER_OBSERVATION_DIR", filepath.Join(dir, "telemetry"))
	db := profileDB(t)
	if out, err := exec.CommandContext(t.Context(), fixture, "--run", dir, scenario).CombinedOutput(); err != nil {
		t.Fatal(err, string(out))
	}
	if err := sampleRuntime(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	if err := inspectRun(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("viewer")
	s.call("GET", "run/accounts", "", 403)
	for kind, want := range map[string]int{"funds": 8, "position": 16, "order": 320, "fill": 428, "capital": 8, "fifo": 16} {
		url := "run/records?kind=" + kind
		count := 0
		for {
			var data struct {
				Items  []json.RawMessage
				Next   int64
				Cut    string
				Frozen bool
			}
			if err := json.Unmarshal(s.call("GET", url, "", 200).Body.Bytes(), &data); err != nil || data.Frozen || data.Cut == "" {
				t.Fatal(err)
			}
			count += len(data.Items)
			if data.Next == 0 {
				break
			}
			if count >= want {
				t.Fatal("unexpected cursor")
			}
			url = fmt.Sprintf("run/records?kind=%s&after=%d&cut=%s", kind, data.Next, data.Cut)
		}
		if count != want {
			t.Fatalf("%s got %d want %d", kind, count, want)
		}
	}
}
