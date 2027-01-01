package main

import (
	"net/http/httptest"
	"os"
	"os/exec"
	"regexp"
	"testing"
	"time"

	"github.com/gin-gonic/gin"
)

// Each run uses the built Vue app, a loopback port and a disposable database
// schema. Browser tests must never point at an operator's manager instance.
func TestBrowser(t *testing.T) {
	if os.Getenv("MANAGER_BROWSER_TESTS") != "1" {
		t.Skip("enable via MANAGER_BROWSER_TESTS=1")
	}
	runBrowser(t)
}

func runBrowser(t *testing.T) {
	t.Helper()
	if os.Getenv("TEST_DATABASE_URL") == "" {
		t.Fatal("browser testing requires TEST_DATABASE_URL")
	}
	fixtureFlag := ""
	if useOfflineFixture(t) {
		fixtureFlag = "1"
	}
	db := testDB(t)
	setupTestMFA(t)
	t.Setenv("MANAGER_OBSERVATION_RUN", "")
	t.Setenv("MANAGER_OBSERVATION_DIR", "")
	if dir := os.Getenv("MANAGER_TEST_OBSERVATIONS"); dir != "" && os.Getenv("MANAGER_INSPECT_BINARY") != "" {
		t.Setenv("MANAGER_OBSERVATION_RUN", "browser")
		t.Setenv("MANAGER_OBSERVATION_DIR", dir)
		if err := inspectRun(t.Context(), db); err != nil {
			t.Fatal(err)
		}
		if err := sampleRuntime(t.Context(), db); err != nil {
			t.Fatal(err)
		}
		t.Setenv("MANAGER_BROWSER_PROOF", "1")
	}
	stop := workers(t.Context(), db, scheduledJob{"report-test", 200 * time.Millisecond, 120 * time.Second, runReportJob}, scheduledJob{"monitor-test", 10 * time.Second, 5 * time.Second, runMonitor})
	defer stop()
	gin.SetMode(gin.TestMode)
	auth, err := newSessions(db, testPassword("admin"), testPassword("viewer"))
	if err != nil {
		t.Fatal(err)
	}
	server := httptest.NewServer(router(db, auth, "../web/dist"))
	defer server.Close()
	args := []string{"run", "test:e2e"}
	if file := os.Getenv("MANAGER_E2E_FILE"); file != "" {
		if os.Getenv("CI") != "" || !regexp.MustCompile(`^[a-z0-9-]+[.]spec[.]ts$`).MatchString(file) {
			t.Fatal("MANAGER_E2E_FILE may only select one local spec file outside CI")
		}
		t.Logf("selected local browser test %s", file)
		args = append(args, "--", "e2e/"+file)
	}
	cmd := exec.Command("npm", args...)
	cmd.Dir = "../web"
	cmd.Env = append(os.Environ(),
		"MANAGER_TEST_SOURCE="+fixtureFlag, "MANAGER_TEST_BRIDGE=", "MANAGER_BRIDGE_SOCKET=",
		"TEST_DATABASE_URL=", "DATABASE_URL=", "MANAGER_ADMIN_PASSWORD=", "MANAGER_VIEWER_PASSWORD=", "MANAGER_E2E_URL="+server.URL)
	cmd.Stdout = os.Stdout
	cmd.Stderr = os.Stderr
	if err := cmd.Run(); err != nil {
		t.Fatal(err)
	}
}
