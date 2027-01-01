package main

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"gtrader/manager/internal/traderlogin"
	"net/http/httptest"
	"strings"
	"testing"
)

func TestDeviceAddresses(t *testing.T) {
	for _, s := range []string{"", "00:00:00:00:00:00", "ff:ff:ff:ff:ff:ff", "01:02:03:04:05:06", "12:34", "00:12:34:56:78:90:12:34"} {
		if canonicalMAC(s) != "" {
			t.Fatalf("accepted invalid address %q", s)
		}
	}
	if canonicalMAC("02-ab-cd-ef-00-01") != "02:AB:CD:EF:00:01" || normalizeDevices([]string{"02-ab-cd-ef-00-01", "02:AB:CD:EF:00:01"}, nil) {
		t.Fatal("MAC canonicalization")
	}
}

func exerciseTraderLogin(t *testing.T, f *fundFixture, order familyOrder) {
	t.Helper()
	a, b := &f.admin, &f.reviewer
	const path = "mandates/devices"
	const allowed = "02:12:34:56:78:AB"
	const other = "02:12:34:56:78:AC"
	pub, key, _ := ed25519.GenerateKey(rand.Reader)
	_, foreign, _ := ed25519.GenerateKey(rand.Reader)
	login := func(p traderlogin.Proof, code int) string {
		w := a.call("POST", "trader/login", fundJSON(a, p), code)
		if code != 200 {
			return ""
		}
		var r struct {
			Token    string
			Accounts []string
		}
		if json.Unmarshal(w.Body.Bytes(), &r) != nil || r.Token == "" || strings.Join(r.Accounts, ",") != "931002,931003" {
			t.Fatal("unexpected trading scope")
		}
		return r.Token
	}
	trade := func(token string, o familyOrder, code int) {
		req := httptest.NewRequest("POST", "/api/trader/simulate", strings.NewReader(fundJSON(a, map[string]any{"orders": []familyOrder{o}})))
		req.Header.Set("X-GTrader-Request", "1")
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("Authorization", "Bearer "+token)
		w := httptest.NewRecorder()
		a.r.ServeHTTP(w, req)
		if w.Code != code || code == 200 && !strings.Contains(w.Body.String(), `"remaining":"398800.00"`) {
			t.Fatalf("simulate %d %.150s", w.Code, w.Body.String())
		}
	}
	var view deviceView
	read := func() {
		w := a.call("GET", path+"?trader=T01", "", 200)
		view = deviceView{}
		if json.Unmarshal(w.Body.Bytes(), &view) != nil {
			t.Fatal("device view")
		}
	}
	read()
	if !view.Current.Restricted || view.Current.Version != 0 {
		t.Fatal("must default to restricted")
	}
	login(traderlogin.Sign("T01", allowed, key), 401)
	var version int64
	approve := func(on bool, macs []string) {
		body := fundJSON(a, map[string]any{"trader": "T01", "restricted": on, "version": version, "addresses": macs, "keys": []string{base64.StdEncoding.EncodeToString(pub)}, "reason": "登记测试终端"})
		b.call("POST", path, body, 403)
		a.call("POST", path, body, 200)
		a.call("POST", path, body, 409)
		read()
		if view.Pending == nil || view.Current.Version != version {
			t.Fatal("pending applied early")
		}
		review := fundJSON(a, map[string]any{"trader": "T01", "version": view.Pending.Version, "decision": "approved", "reason": "独立核验"})
		a.call("POST", path, review, 403)
		b.call("POST", path, review, 200)
		version = view.Pending.Version
		read()
		if view.Pending != nil || view.Current.Restricted != on || view.Current.Version != version {
			t.Fatal("approval not visible")
		}
	}
	approve(true, []string{})
	login(traderlogin.Sign("T01", allowed, key), 401)
	approve(true, []string{"02-12-34-56-78-ab", "02:00:00:00:00:01"})
	login(traderlogin.Sign("T01", "", key), 401)
	login(traderlogin.Sign("T01", other, key), 401)
	login(traderlogin.Sign("T01", allowed, foreign), 401)
	login(traderlogin.Sign("T02", allowed, key), 401)
	forged := traderlogin.Sign("T01", other, key)
	forged.MAC = allowed
	login(forged, 401)
	proof := traderlogin.Sign("T01", allowed, key)
	token := login(proof, 200)
	login(proof, 401)
	trade(token, order, 200)
	wrong := order
	wrong.Trader = "T02"
	trade(token, wrong, 403)
	approve(false, []string{})
	trade(token, order, 401)
	token = login(traderlogin.Sign("T01", other, key), 200)
	login(traderlogin.Sign("T01", other, foreign), 401)
	approve(true, []string{allowed})
	trade(token, order, 401)
	login(traderlogin.Sign("T01", other, key), 401)
}
