//go:build uatqt

package main

import (
	"bytes"
	"context"
	"encoding/json"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
	"testing"
	"time"

	"github.com/gin-gonic/gin"
	"gtrader/manager/internal/uatorders"
)

// The fixture clicks Qt buttons and waits at each barrier. Exercise the actual
// admin handler against the same live socket before allowing the next click.
// This test does not start a network listener or provision a database.
func TestQtOrderMirror(t *testing.T) {
	exerciseQtOrders(t, false)
}

// Reuse the actual manager router, disposable test schema and built Vue app.
// The browser advances the Qt fixture through local files, never the order API.
func TestQtOrderBrowser(t *testing.T) {
	if os.Getenv("MANAGER_BROWSER_TESTS") != "1" {
		t.Skip("enable via MANAGER_BROWSER_TESTS=1")
	}
	if os.Getenv("CI") != "" {
		t.Fatal("the dedicated browser spec is for local use only")
	}
	t.Setenv("MANAGER_E2E_FILE", "uat-orders.spec.ts")
	t.Setenv("MANAGER_TEST_SOURCE", "")
	t.Setenv("MANAGER_TEST_BRIDGE", "")
	t.Setenv("MANAGER_TEST_OBSERVATIONS", "")
	exerciseQtOrders(t, true)
}

func exerciseQtOrders(t *testing.T, browser bool) {
	t.Helper()
	build := os.Getenv("GTRADER_UAT_BUILD")
	if !filepath.IsAbs(build) {
		t.Fatal("GTRADER_UAT_BUILD must be the absolute build directory")
	}
	for _, tc := range []struct {
		name, vendor, symbol, sys string
		blocked                   bool
	}{
		{"ctp", "CTP", "rb2501", "C042", false},
		{"tap", "TAP", "ES2412", "T042", false},
		{"tap_missing_state", "TAP", "", "", true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			// Keep the Unix socket name short even on macOS.
			root, err := os.MkdirTemp("/tmp", "gt-qt-")
			if err != nil {
				t.Fatal(err)
			}
			defer os.RemoveAll(root)
			dir := filepath.Join(root, "batch")
			args := []string{dir, tc.vendor, root}
			stages := []string{"WAITING", "WORKING", "CANCELED"}
			if tc.blocked {
				args = append(args, "--missing-state")
				stages = []string{"BLOCKED"}
			}
			ctx, cancel := context.WithTimeout(t.Context(), 60*time.Second)
			defer cancel()
			cmd := exec.CommandContext(ctx, filepath.Join(build, "gtrader_uat_qt_test"), args...)
			cmd.Env = append(os.Environ(), "QT_QPA_PLATFORM=offscreen")
			var stderr bytes.Buffer
			cmd.Stderr = &stderr
			if err := cmd.Start(); err != nil {
				t.Fatal(err)
			}
			done := make(chan struct{})
			var exit error
			go func() { exit = cmd.Wait(); close(done) }()
			defer func() { cancel(); <-done }()
			setUAT(t, dir, "qt-check", "qt", tc.vendor)
			waitForQt := func(step string) {
				t.Helper()
				for {
					if _, err := os.Stat(filepath.Join(root, step+".png")); err == nil {
						break
					}
					select {
					case <-done:
						t.Fatalf("Qt exited before %s: %v %s", step, exit, stderr.String())
					case <-ctx.Done():
						t.Fatal("Qt barrier timeout", step)
					case <-time.After(20 * time.Millisecond):
					}
				}
			}
			if browser {
				step := "ready"
				if tc.blocked {
					step = "blocked"
				}
				waitForQt(step)
				t.Setenv("MANAGER_QT_TEST_DIR", root)
				t.Setenv("MANAGER_QT_EXPECT", step)
				runBrowser(t)
				<-done
				if exit != nil {
					t.Fatal(exit, stderr.String())
				}
				return
			}
			batch, err := configuredUAT()
			if err != nil {
				t.Fatal(err)
			}
			handler := &sessions{uat: batch}
			read := func(status int) []byte {
				t.Helper()
				w := httptest.NewRecorder()
				c, _ := gin.CreateTestContext(w)
				c.Request = httptest.NewRequest("GET", "/uat/orders", nil)
				handler.uatOrders(c)
				if w.Code != status {
					t.Fatalf("unexpected status %d %s", w.Code, w.Body.String())
				}
				return w.Body.Bytes()
			}
			var prior []uatorders.History
			for _, stage := range stages {
				step := map[string]string{"WAITING": "ready", "WORKING": "working", "CANCELED": "canceled", "BLOCKED": "blocked"}[stage]
				waitForQt(step)
				var report struct {
					Stage, Run, Source string
					ReadOnly           bool
					Orders             map[string][]uatorders.History
				}
				if err := json.Unmarshal(read(200), &report); err != nil {
					t.Fatal(err)
				}
				if !report.ReadOnly || report.Run != "qt-check" || report.Source != "qt" || report.Stage != stage {
					t.Fatalf("unexpected report %+v", report)
				}
				if stage == "WAITING" || stage == "BLOCKED" {
					if len(report.Orders) != 0 {
						t.Fatal("unexpected order before admission")
					}
				} else {
					rows := report.Orders[tc.vendor]
					if len(rows) != 3 || len(report.Orders) != 1 {
						t.Fatal("expected three matching sources")
					}
					for j, src := range []string{"client", "platform", "counter"} {
						want := uatorders.Event{
							Source: src, Run: "qt-check", Vendor: tc.vendor, Day: "20241128",
							Symbol: tc.symbol, Ref: "000042", Sys: tc.sys, Side: "BUY", Price: "100",
							Lots: "1", State: "WORKING", Filled: "0", Line: 2 + j,
						}
						if rows[j].Working != want {
							t.Fatalf("unexpected working order %+v", rows[j])
						}
						if stage == "CANCELED" {
							if rows[j].Working != prior[j].Working {
								t.Fatal("changed working prefix")
							}
							want.State = "CANCELED"
							want.Line += 3
							if rows[j].Canceled != want {
								t.Fatalf("unexpected cancellation %+v", rows[j])
							}
						} else if rows[j].Canceled != (uatorders.Event{}) {
							t.Fatal("premature cancellation")
						}
					}
					prior = rows
				}
				if err := os.WriteFile(filepath.Join(root, step+".go"), nil, 0600); err != nil {
					t.Fatal(err)
				}
			}
			<-done
			if exit != nil {
				t.Fatal(exit, stderr.String())
			}
			var disconnected map[string]json.RawMessage
			if err := json.Unmarshal(read(409), &disconnected); err != nil {
				t.Fatal(err)
			}
			if disconnected["error"] == nil || disconnected["orders"] != nil {
				t.Fatal("stale orders after disconnect")
			}
		})
	}
}
