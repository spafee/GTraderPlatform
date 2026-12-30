package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func simulatedStatus(day, seq string) map[string]any {
	m := map[string]any{"day": day, "sequence": seq, "generation": "18446744073709551615", "tenant": "1", "partition": "99", "elapsed_ns": "40009",
		"state": "closed", "schema": 2, "source": "offline", "version": "11", "kind": "runtime", "orders_per_second": nil,
		"monitor": nil, "refusals": map[string]int{"quote": 0, "report": 0, "cancel": 0, "dispatch": 0, "submit": 0, "pressure": 0},
		"a_b_ns": nil, "b_c_ns": nil, "a_c_ns": nil, "a_d_ns": map[string]int{"p50": 50, "p99": 99, "p999": 112, "max": 124}}
	for _, k := range strings.Fields("orders reports corrections fills cancel_requests venue_rejects invalid_times dropped queue_depth queue_capacity queue_peak peak_backlog peak_pending peak_active peak_planned_bytes switches failures warnings timed window") {
		m[k] = 0
	}
	return m
}

func TestRuntimeSnapshot(t *testing.T) {
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	dir := t.TempDir()
	t.Setenv("MANAGER_OBSERVATION_RUN", "offline-run-1")
	t.Setenv("MANAGER_OBSERVATION_DIR", dir)
	file := filepath.Join(dir, "status.json")
	current := simulatedStatus("20261225", "19")
	write := func() {
		b, e := json.Marshal(current)
		if e != nil {
			t.Fatal(e)
		}
		if e = os.WriteFile(file, b, 0600); e != nil {
			t.Fatal(e)
		}
	}
	ctx := t.Context()
	write()
	for i := 0; i < 2; i++ {
		if err := sampleRuntime(ctx, db); err != nil {
			t.Fatal(err)
		}
	}
	check := func(want bool) {
		t.Helper()
		w := s.call("GET", "monitor/runtime", "", 200)
		if !strings.Contains(w.Body.String(), `"generation":"18446744073709551615"`) || strings.Contains(w.Body.String(), `"stale":true`) != want {
			t.Fatal(w.Body.String())
		}
	}
	check(false)
	current["dropped"] = 9
	write()
	if sampleRuntime(ctx, db) == nil {
		t.Fatal("conflict")
	}
	check(true)
	current["sequence"] = "18"
	write()
	if sampleRuntime(ctx, db) == nil {
		t.Fatal("older sequence")
	}
	current["sequence"] = "20"
	write()
	old := time.Now().Add(-time.Hour)
	if err := os.Chtimes(file, old, old); err != nil {
		t.Fatal(err)
	}
	if err := sampleRuntime(ctx, db); err != nil {
		t.Fatal(err)
	}
	check(true)
	var count int
	if err := db.QueryRow(ctx, "SELECT count(*) FROM manager_runtime_samples").Scan(&count); err != nil || count != 2 {
		t.Fatal(count, err)
	}
	for k, bad := range map[string]any{"sequence": "18446744073709551616", "day": "20260230", "source": "live", "monitor": map[string]int{}, "fills": 1.5, "kind": "fill", "a_c_ns": false} {
		previous := current[k]
		current[k] = bad
		write()
		if sampleRuntime(ctx, db) == nil {
			t.Fatal("invalid", k)
		}
		current[k] = previous
	}
	current["sequence"] = "21"
	current["alarm_events"], current["alarm_details"] = alarmSample()
	write()
	if err := sampleRuntime(ctx, db); err != nil {
		t.Fatal(err)
	}
	check(false)
	if err := os.Remove(file); err != nil {
		t.Fatal(err)
	}
	check(true)
	w := s.call("GET", "monitor/runtime", "", 200)
	if !strings.Contains(w.Body.String(), `"last_recovery_ns":"18446744073709551615"`) {
		t.Fatal("missing retained alarm", w.Body.String())
	}
}

func alarmSample() (map[string]uint64, map[string]map[string]any) {
	events := map[string]uint64{}
	details := map[string]map[string]any{}
	for _, k := range strings.Fields("backlog stalled writer_failed standby capacity disk protected isolated copy_lost telemetry_dropped") {
		events[k] = 0
		details[k] = map[string]any{"samples": 0, "duration_ns": 0, "peak": 0, "last_recovery_ns": 0, "active": false}
	}
	events["backlog"] = 1
	details["backlog"] = map[string]any{"samples": 3, "duration_ns": ^uint64(0), "peak": 19, "last_recovery_ns": ^uint64(0), "active": false}
	return events, details
}

func TestRuntimeAlarmDetails(t *testing.T) {
	m := simulatedStatus("20261225", "19")
	decode := func() (map[string]any, error) {
		b, err := json.Marshal(m)
		if err != nil {
			t.Fatal(err)
		}
		return decodeObservation(b)
	}
	events, details := alarmSample()
	m["alarm_events"] = events
	legacy, err := decode()
	if err != nil || legacy["alarm_details"] != nil || legacy["alarm_events"] == nil || legacy["alarm_events"].(map[string]any)["backlog"] != "1" {
		t.Fatal("event-only snapshot", legacy, err)
	}
	m["alarm_details"] = details
	m["dropped"] = 3
	m["alarm_dropped_through"] = 4
	if _, err := decode(); err == nil {
		t.Fatal("alarm cutoff past dropped count")
	}
	m["alarm_dropped_through"] = 0
	result, err := decode()
	if err != nil || result["alarm_details"] == nil || result["alarm_dropped_through"] != "0" {
		t.Fatal("missing alarm measurements", err)
	}
	backlog := result["alarm_details"].(map[string]any)["backlog"].(map[string]any)
	if backlog["duration_ns"] != "18446744073709551615" || backlog["samples"] != "3" || backlog["active"] != false {
		t.Fatal("lossy alarm", backlog)
	}
	for k, bad := range map[string]any{"samples": 0, "duration_ns": -1, "peak": 2.5, "last_recovery_ns": "1", "active": 1} {
		valid := details["backlog"][k]
		details["backlog"][k] = bad
		if _, err := decode(); err == nil {
			t.Fatal("invalid measurement", k)
		}
		details["backlog"][k] = valid
	}
	events["backlog"] = 4
	if _, err := decode(); err == nil {
		t.Fatal("events exceed samples")
	}
	events["backlog"] = 1
	delete(m, "alarm_events")
	if _, err := decode(); err == nil {
		t.Fatal("details without counts")
	}
	m["alarm_events"] = events
	delete(details, "telemetry_dropped")
	if _, err := decode(); err == nil {
		t.Fatal("incomplete details")
	}
	delete(m, "alarm_details")
	delete(m, "alarm_dropped_through")
	delete(events, "disk")
	if _, err := decode(); err == nil {
		t.Fatal("incomplete counts")
	}
}

func TestRuntimeContradictoryKeys(t *testing.T) {
	b, err := json.Marshal(simulatedStatus("20261225", "19"))
	if err != nil {
		t.Fatal(err)
	}
	for _, bad := range []string{strings.Replace(string(b), `"sequence":`, `"sequence":"20","sequence":`, 1), strings.Replace(string(b), `"p99":`, `"p99":15,"p99":`, 1)} {
		if _, err := decodeObservation([]byte(bad)); err == nil {
			t.Fatal("ambiguous observation")
		}
	}
}

func TestRuntimeAlarmFixture(t *testing.T) {
	dir := os.Getenv("MANAGER_TEST_OBSERVATIONS")
	if dir == "" {
		t.Skip("provide isolated continuous_sim directory")
	}
	snapshot, _, err := readRuntimeFile(dir)
	if err != nil || snapshot["alarm_details"] == nil || snapshot["alarm_events"] == nil {
		t.Fatal("missing controller measurements", err)
	}
	if snapshot["state"] != "closed" || snapshot["dropped"] != "0" {
		t.Fatal("incomplete fixture", snapshot["state"], snapshot["dropped"])
	}
}
