package deskrouter

import (
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"
)

func TestDeskRouterDispatch(t *testing.T) {
	port := func(s *httptest.Server) int { return s.Listener.Addr().(*net.TCPAddr).Port }
	api := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { w.WriteHeader(204) }))
	defer api.Close()
	var count atomic.Int32
	trader := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		count.Add(1)
		if r.URL.Path == "/api/trader/simulate" {
			conn, _, err := w.(http.Hijacker).Hijack()
			if err != nil {
				t.Error(err)
				return
			}
			conn.Close()
			return
		}
		body, err := io.ReadAll(r.Body)
		if err != nil || string(body) != "input" || r.Host != "desk.test" || r.Header.Get("X-Order-Request") != "r17" || r.Header.Get("Authorization") != "Bearer sample" || r.Header.Get("Cookie") != "session=test" || r.URL.RawQuery != "a=1&b=2" {
			t.Error("incomplete forwarded request")
		}
		w.WriteHeader(201)
	}))
	defer trader.Close()
	h, err := New(port(api), port(trader))
	if err != nil {
		t.Fatal(err)
	}
	call := func(method, path string, status int) {
		t.Helper()
		r := httptest.NewRequest(method, path+"?a=1&b=2", strings.NewReader("input"))
		r.Host = "desk.test"
		r.Header.Set("Authorization", "Bearer sample")
		r.Header.Set("Cookie", "session=test")
		r.Header.Set("X-Order-Request", "r17")
		w := httptest.NewRecorder()
		h.ServeHTTP(w, r)
		if w.Code != status {
			t.Fatalf("%s: %d %s", path, w.Code, w.Body)
		}
		if status == 502 && (!strings.Contains(w.Body.String(), "未决") || w.Header().Get("Cache-Control") != "no-store") {
			t.Fatal("ambiguous response")
		}
	}
	call("GET", "/api/me", 204)
	call("POST", "/api/trader/login", 201)
	call("GET", "/api/trader/orders", 405)
	call("POST", "/api/trader/other", 404)
	call("GET", "/api/mandates/trading-book", 201)
	call("POST", "/api/mandates/trading-book/export", 201)
	call("GET", "/api/mandates/trading-book/export", 405)
	call("POST", "/api/trader/simulate", 502)
	if count.Load() != 4 {
		t.Fatal("unexpected replay", count.Load())
	}
	api.Close()
	call("GET", "/api/me", 502)
	call("POST", "/api/trader/orders", 201)
	if _, err := New(1234, 1234); err == nil {
		t.Fatal("same port")
	}
	if _, err := New(1234, 65536); err == nil {
		t.Fatal("invalid port")
	}
}
