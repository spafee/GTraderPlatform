package main

import (
	"encoding/json"
	"testing"
	"time"
)

func TestMarketWallTimeRequiresUniqueInstant(t *testing.T) {
	for _, c := range []struct{ zone, date, hour, want string }{
		{"America/New_York", "2026-03-08", "02:15", ""},
		{"America/New_York", "2026-11-01", "01:30", ""},
		{"America/New_York", "2026-11-01", "03:00", "2026-11-01T08:00:00Z"},
		{"Australia/Lord_Howe", "2026-04-05", "01:45", ""},
		{"Pacific/Apia", "2011-12-30", "10:00", ""},
		{"UTC", "2026-02-29", "12:00", ""},
		{"Asia/Shanghai", "2026-12-24", "21:00", "2026-12-24T13:00:00Z"},
		{"Asia/Shanghai", "2026-12-24", "9:00", ""},
	} {
		value, err := marketInstant(c.zone, c.date, c.hour)
		if (c.want == "") != (err != nil) || err == nil && value.Format(time.RFC3339) != c.want {
			t.Errorf("%+v got %v %v", c, value, err)
		}
	}
}

func TestMarketClockOwnershipAndClosures(t *testing.T) {
	s, op := accessFixture(t)
	signInOperator(&op, accessPassword)
	const path = "market-clock?market=SHFE&at="
	const begin = "2026-12-24T13:00:00Z"
	op.call("GET", path+begin, "", 403)
	s.call("GET", path+"2026-12-24T13:00:00", "", 400)
	s.call("GET", "market-clock?market=NOTLISTED&at="+begin, "", 404)
	check := func(at, state, day, owner string) marketClockResult {
		t.Helper()
		var out marketClockResult
		w := s.call("GET", path+at, "", 200)
		if err := json.Unmarshal(w.Body.Bytes(), &out); err != nil || out.State != state || out.Natural != day || (owner == "") != (out.TradingDay == nil) || (out.TradingDay != nil && *out.TradingDay != owner) {
			t.Fatalf("%s -> %+v, %v", at, out, err)
		}
		return out
	}
	const prev = "2026-12-24"
	const next = "2026-12-25"
	check("2026-12-24T12:59:59.999Z", "outside", prev, "")
	night := check(begin, "session", prev, next)
	if night.Local != "2026-12-24T21:00:00+08:00" || night.Slot != "NIGHT" || night.Previous == nil || *night.Previous != prev || night.Next == nil || *night.Next != "2026-12-28" {
		t.Fatalf("wrong bounds: %+v", night)
	}
	check("2026-12-25T02:29:59%2B08:00", "session", next, next)
	check("2026-12-24T18:30:00Z", "outside", next, "")
	check("2026-12-25T03:30:00Z", "break", next, next)
	check("2026-12-26T00:30:00Z", "closed", "2026-12-26", "")
	check("2027-01-02T00:30:00Z", "missing", "2027-01-02", "")
	s.call("PUT", "ops/calendar", `{"fields":{"market":"SHFE","day":"2026-12-25","state":"closed","note":"模拟临时休市","daytype":"special"},"version":1,"reason":"演练覆盖旧时段"}`, 200)
	check(begin, "closed", prev, "")
}
