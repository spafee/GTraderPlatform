// Package deskrouter dispatches a single local TLS terminator's requests
// to the independent management and offline trader processes.
package deskrouter

import (
	"errors"
	"net"
	"net/http"
	"net/http/httputil"
	"net/url"
	"strconv"
	"strings"
	"time"
)

func Address(port int) (string, error) {
	if port < 1024 || port > 65535 {
		return "", errors.New("expected a loopback port between 1024 and 65535")
	}
	return net.JoinHostPort("127.0.0.1", strconv.Itoa(port)), nil
}

func upstream(port int) (http.Handler, error) {
	addr, err := Address(port)
	if err != nil {
		return nil, err
	}
	target := &url.URL{Scheme: "http", Host: addr}
	return &httputil.ReverseProxy{
		Rewrite: func(p *httputil.ProxyRequest) {
			p.SetURL(target)
			// Preserve the public host for same-origin websocket checks. Never
			// accept a client-controlled backend or inherit a proxy from the shell.
			p.Out.Host = p.In.Host
		},
		// A fresh backend connection prevents transparent replays after a stale
		// keepalive. A lost reply is unresolved, never a reason to change owner.
		Transport: &http.Transport{DialContext: (&net.Dialer{Timeout: 3 * time.Second}).DialContext, DisableKeepAlives: true, ResponseHeaderTimeout: 2 * time.Minute},
		ErrorHandler: func(w http.ResponseWriter, _ *http.Request, _ error) {
			w.Header().Set("Cache-Control", "no-store")
			w.Header().Set("Content-Type", "application/json; charset=utf-8")
			w.WriteHeader(http.StatusBadGateway)
			_, _ = w.Write([]byte(`{"error":"服务回执不可用，写入结果未决，请先核对原请求"}`))
		},
	}, nil
}

func New(apiPort, traderPort int) (http.Handler, error) {
	if apiPort == traderPort {
		return nil, errors.New("management and trader ports must be different")
	}
	api, err := upstream(apiPort)
	if err != nil {
		return nil, err
	}
	trader, err := upstream(traderPort)
	if err != nil {
		return nil, err
	}
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		path := r.URL.Path
		if r.URL.IsAbs() || r.Method == http.MethodConnect || !strings.HasPrefix(path, "/") {
			http.Error(w, "invalid request target", http.StatusBadRequest)
			return
		}
		switch path {
		case "/api/mandates/trading-book/export", "/api/trader/login", "/api/trader/simulate", "/api/trader/orders":
			if r.Method != http.MethodPost {
				w.Header().Set("Allow", "POST")
				w.WriteHeader(http.StatusMethodNotAllowed)
				return
			}
		case "/api/mandates/trading-book":
			if r.Method != http.MethodGet {
				w.Header().Set("Allow", "GET")
				w.WriteHeader(http.StatusMethodNotAllowed)
				return
			}
		default:
			if strings.HasPrefix(path, "/api/trader/") || strings.HasPrefix(path, "/api/mandates/trading-book/") {
				http.NotFound(w, r)
				return
			}
			api.ServeHTTP(w, r)
			return
		}
		if r.URL.EscapedPath() != path {
			http.Error(w, "invalid route", http.StatusBadRequest)
			return
		}
		w.Header().Set("Cache-Control", "no-store")
		trader.ServeHTTP(w, r)
	}), nil
}
