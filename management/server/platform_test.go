package main

import (
	"context"
	"encoding/json"
	"errors"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/coder/websocket"
	"google.golang.org/protobuf/proto"
	"gtrader/manager/bridge"
)

// A short private path keeps the Unix socket below macOS's sockaddr_un limit.
// Register removal first: process termination must run before removal.
func platformTestDir(t *testing.T) string {
	t.Helper()
	dir, err := os.MkdirTemp("/tmp", "gtm-bridge-*")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if err := os.RemoveAll(dir); err != nil {
			t.Errorf("remove isolated fixture: %v", err)
		}
	})
	return dir
}

// Never inherit an operator's socket. A browser-only test run stays independent
// of the optional C++ fixture, even when the operator's bridge is configured.
func useOfflineFixture(t *testing.T) bool {
	t.Helper()
	t.Setenv("MANAGER_BRIDGE_SOCKET", "")
	source, bin := os.Getenv("MANAGER_TEST_SOURCE"), os.Getenv("MANAGER_TEST_BRIDGE")
	if source == "" || bin == "" {
		return false
	}
	if !filepath.IsAbs(source) || !filepath.IsAbs(bin) {
		t.Fatal("offline test executables require absolute paths")
	}
	dir := platformTestDir(t)
	cmd := exec.Command(bin, "--store", dir, "--source", source)
	cmd.Env = []string{"TZ=UTC", "LANG=C"}
	cmd.Stderr = os.Stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	exited := make(chan struct{})
	var waitErr error
	go func() { waitErr = cmd.Wait(); close(exited) }()
	t.Cleanup(func() {
		select {
		case <-exited:
			if !t.Failed() {
				t.Error("isolated bridge exited before cleanup")
			}
			return
		default:
		}
		if err := cmd.Process.Signal(os.Interrupt); err != nil && !errors.Is(err, os.ErrProcessDone) {
			t.Errorf("stop isolated bridge: %v", err)
		}
		select {
		case <-exited:
			if waitErr != nil {
				t.Errorf("bridge shutdown: %v", waitErr)
			}
		case <-time.After(25 * time.Second):
			_ = cmd.Process.Kill()
			<-exited
			t.Error("isolated bridge did not stop gracefully")
		}
	})
	t.Setenv("MANAGER_BRIDGE_SOCKET", filepath.Join(dir, "offline.sock"))
	timer := time.NewTimer(10 * time.Second)
	defer timer.Stop()
	poll := time.NewTicker(10 * time.Millisecond)
	defer poll.Stop()
	for {
		select {
		case <-exited:
			t.Fatalf("bridge exited before readiness: %v", waitErr)
		case <-timer.C:
			t.Fatal("isolated bridge socket unavailable")
		case <-poll.C:
			if platformSocket() != "" {
				return true
			}
		}
	}
}

func platformRecords(s *clientFixture, configured bool) []platformRecord {
	s.t.Helper()
	var data struct {
		Configured bool             `json:"configured"`
		Items      []platformRecord `json:"items"`
	}
	w := s.call("GET", "platform", "", 200)
	if err := json.Unmarshal(w.Body.Bytes(), &data); err != nil || data.Configured != configured || data.Items == nil {
		s.t.Fatalf("platform list: configured=%v error=%v", data.Configured, err)
	}
	return data.Items
}

func TestPlatformProjection(t *testing.T) {
	t.Run("disconnected", func(t *testing.T) {
		t.Setenv("MANAGER_BRIDGE_SOCKET", "")
		s := adminAccounts(t)
		const input = `{"day":"2026-12-24","reason":"模拟连接中断"}`
		s.call("POST", "platform/capture", input, 503)
		if len(platformRecords(&s, false)) != 0 {
			t.Fatal("unconfigured source registered an intent")
		}
		// Keep a socket entry but close the listener. This forces loss of
		// contact after the intent check without touching any live service.
		path := filepath.Join(platformTestDir(t), "offline.sock")
		listener, err := net.ListenUnix("unix", &net.UnixAddr{Name: path, Net: "unix"})
		if err != nil {
			t.Fatal(err)
		}
		listener.SetUnlinkOnClose(false)
		if err := listener.Close(); err != nil {
			t.Fatal(err)
		}
		t.Setenv("MANAGER_BRIDGE_SOCKET", path)
		s.call("POST", "platform/capture", input, 409)
		s.call("POST", "platform/capture", input, 409)
		s.call("POST", "platform/observe", input, 409)
		rows := platformRecords(&s, true)
		if len(rows) != 1 || rows[0].State != "unknown" || rows[0].Evidence != nil || rows[0].ObservedAt != nil {
			t.Fatal("lost result must remain unknown without a receipt")
		}
		readAudit(t, &s, "action=登记离线投影意图", 1)
		loadTradePage(&s, "orders?source=platform&day=2026-12-24", 0)
	})
	t.Run("independent_source", func(t *testing.T) {
		if !useOfflineFixture(t) {
			t.Skip("provide MANAGER_TEST_SOURCE and MANAGER_TEST_BRIDGE for the C++ offline fixture")
		}
		s := adminAccounts(t)
		viewer := clientFixture{t: t, r: s.r}
		viewer.signIn("viewer")
		const input = `{"day":"2026-12-25","reason":"离线投影核对"}`
		viewer.call("POST", "platform/capture", input, 403)
		viewer.call("POST", "platform/observe", input, 403)
		s.call("POST", "platform/capture", `{"day":"2026-02-29","reason":"无效日期"}`, 400)
		s.call("POST", "platform/observe", input, 404)
		if len(platformRecords(&s, true)) != 0 {
			t.Fatal("unrequested platform activity")
		}
		loadTradePage(&s, "orders?source=platform", 0)
		type observation struct {
			Frame    platformFrame    `json:"frame"`
			Evidence *bridge.Snapshot `json:"evidence"`
		}
		fetch := func(action string) observation {
			t.Helper()
			var observation observation
			w := s.call("POST", "platform/"+action, input, 200)
			if err := json.Unmarshal(w.Body.Bytes(), &observation); err != nil {
				t.Fatal(err)
			}
			mapped, err := platformTrade(tradeDay, observation.Evidence)
			if err != nil || mapped != observation.Frame || observation.Evidence.State != "prepared" || observation.Evidence.Receipt != "0" {
				t.Fatalf("unconfirmed platform projection mismatch: %v", err)
			}
			return observation
		}
		first := fetch("capture")
		s.call("POST", "platform/capture", input, 409)
		for range 2 {
			next := fetch("observe")
			if first.Frame != next.Frame || !proto.Equal(first.Evidence, next.Evidence) {
				t.Fatal("observation changed proof")
			}
		}
		rows := platformRecords(&viewer, true)
		if len(rows) != 1 || rows[0].Day != tradeDay || rows[0].By != "admin" || rows[0].State != "prepared" ||
			rows[0].ObservedAt == nil || !proto.Equal(rows[0].Evidence, first.Evidence) {
			t.Fatal("stored proof differs from observed evidence")
		}
		frame := first.Frame
		const query = "?source=platform&day=2026-12-25&account=8001012"
		orders := loadTradePage(&viewer, "orders"+query, 1)
		fills := loadTradePage(&viewer, "fills"+query, 1)
		positions := loadTradePage(&viewer, "positions"+query, 1)
		order, fill, pos := orders.Items[0], fills.Items[0], positions.Items[0]
		at, err := time.Parse(time.RFC3339Nano, orders.AsOf)
		observed, parseErr := time.Parse(time.RFC3339, frame.At)
		if err != nil || parseErr != nil || !at.Equal(observed) || orders.Cutoff != strconv.FormatInt(frame.Cutoff, 10) ||
			fills.Cutoff != orders.Cutoff || positions.Cutoff != orders.Cutoff ||
			order.OrderID != frame.Order || fill.OrderID != frame.Order || fill.FillID != frame.Fill || order.Account != frame.Account ||
			order.Market != frame.Market || order.Contract != frame.Contract || order.Product != frame.Product || order.Strategy != frame.Strategy ||
			order.Filled != strconv.Itoa(frame.Lots) || order.Filled != fill.Quantity || pos.Quantity != order.Filled ||
			fill.Price != frame.Price || order.Price != frame.Price || pos.AvgPrice != frame.Price {
			t.Fatal("business projection changed or double-counted")
		}
		loadTradePage(&viewer, "fills?source=simulation&account=8001012", 0)
		readAudit(t, &s, "action=登记离线投影意图", 1)
		readAudit(t, &s, "action=核对离线平台投影", 3)
	})
}

func TestLive(t *testing.T) {
	db := testDB(t)
	r := testRouter(t, db)
	s := clientFixture{t: t, r: r}
	server := httptest.NewServer(r)
	defer server.Close()
	ctx, cancel := context.WithTimeout(t.Context(), 25*time.Second)
	defer cancel()
	url := "ws" + strings.TrimPrefix(server.URL, "http") + "/api/live"
	dial := func(origin string, want int) *websocket.Conn {
		t.Helper()
		headers := http.Header{}
		if origin != "" {
			headers.Set("Origin", origin)
		}
		if s.cookie != nil {
			headers.Set("Cookie", s.cookie.Name+"="+s.cookie.Value)
		}
		conn, resp, err := websocket.Dial(ctx, url, &websocket.DialOptions{HTTPHeader: headers})
		if want == 101 {
			if err != nil || conn == nil {
				t.Fatal("authenticated same-origin subscription rejected")
			}
			return conn
		}
		if conn != nil {
			_ = conn.CloseNow()
		}
		if err == nil || resp == nil || resp.StatusCode != want {
			t.Fatalf("expected websocket rejection with status %d", want)
		}
		return nil
	}
	dial(server.URL, 401)
	s.signIn("viewer")
	dial("", 403)
	dial("https://unrelated.invalid", 403)
	conn := dial(server.URL, 101)
	defer conn.CloseNow()
	typ, msg, err := conn.Read(ctx)
	if err != nil || typ != websocket.MessageText {
		t.Fatal("missing projection invalidation tick")
	}
	if _, err := time.Parse(time.RFC3339Nano, string(msg)); err != nil {
		t.Fatal("subscription must contain only a timestamp")
	}
	s.call("POST", "logout", "{}", 200)
	_, _, err = conn.Read(ctx)
	if websocket.CloseStatus(err) != websocket.StatusPolicyViolation {
		t.Fatal("logged-out subscription should be closed")
	}
	dial(server.URL, 401)
}
