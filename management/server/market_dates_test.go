package main

import (
	"errors"
	"testing"
	"time"
)

func TestScheduleMarketDates(t *testing.T) {
	ctx := t.Context()
	tx, err := testDB(t).Begin(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback(ctx)

	// These changes are local to the fixture transaction. Never fill a gap
	// from another exchange, even if it shares the same timezone.
	_, err = tx.Exec(ctx, `
INSERT INTO manager_ops_exchange(code,name,timezone,region) VALUES ('EMPTY','无日历','UTC','UNKNOWN');
INSERT INTO manager_ops_calendar(market,day,state,daytype,note) VALUES
    ('SHFE','2026-12-29','closed','special','临时休市'),
    ('SHFE','2026-12-30','open','special','临时开市');
DELETE FROM manager_ops_calendar WHERE market='SHFE' AND day='2026-12-26';
DELETE FROM manager_roll_calendar WHERE day='2026-12-24';`)
	if err != nil {
		t.Fatal(err)
	}
	all, err := scheduleMarkets(ctx, tx)
	if err != nil {
		t.Fatal(err)
	}
	const sh = "Asia/Shanghai"
	const d24, d25, d28 = "2026-12-24", "2026-12-25", "2026-12-28"
	want := []marketDates{
		{"CFFEX", sh, d24, d25},
		{"DCE", sh, d24, d25},
		{"EMPTY", "UTC", "", ""},
		{"SHFE", sh, d24, d25},
		{"SIMX", rollZone, d25, d28},
	}
	if len(all) != len(want) {
		t.Fatalf("unexpected markets: %+v", all)
	}
	for i, d := range want {
		if all[i] != d {
			t.Errorf("market %d got %+v, want %+v", i, all[i], d)
		}
	}
	for _, d := range []marketDates{
		{"CFFEX", sh, d25, d28}, {"SIMX", rollZone, d25, d28},
		{"SHFE", sh, d28, "2026-12-30"},
	} {
		got, err := scheduleDates(ctx, tx, d.Market, d.Day)
		if err != nil || got != d {
			t.Errorf("got %+v, %v, want %+v", got, err, d)
		}
	}
	for _, pair := range [][2]string{
		{"SHFE", d25}, {"SHFE", "2026-12-29"}, {"DCE", "2026-12-26"},
		{"SIMX", d24}, {"SIMX", d28}, {"EMPTY", d24}, {"MISSING", d24},
		{"CFFEX", "2026-02-29"},
	} {
		var issue rollIssue
		if _, err := scheduleDates(ctx, tx, pair[0], pair[1]); !errors.As(err, &issue) || issue.code != 400 {
			t.Errorf("expected calendar refusal for %v, got %v", pair, err)
		}
	}
}

func TestScheduleInstantsPerMarket(t *testing.T) {
	// The spring transition is a 23-hour natural day in New York. A 24-hour
	// offset would move the first trigger to a different wall-clock time.
	p := dayPlan{
		Cutoff:  pointPlan{"timed", "21:00", -1},
		Roll:    pointPlan{"timed", "16:00", 0},
		Settle:  pointPlan{"timed", "15:00", 0},
		Publish: pointPlan{"timed", "00:05", 1},
	}
	d := marketDates{"SIMX", rollZone, "2026-03-08", "2026-03-09"}
	got, err := scheduleInstants(d, p)
	if err != nil || len(got) != 4 {
		t.Fatalf("expected four timed actions: %v %v", got, err)
	}
	for key, want := range map[string]string{
		"cutoff":  "2026-03-08T02:00:00Z",
		"roll":    "2026-03-08T20:00:00Z",
		"settle":  "2026-03-08T19:00:00Z",
		"publish": "2026-03-09T04:05:00Z",
	} {
		if got[key].Format(time.RFC3339) != want {
			t.Errorf("%s got %v, want %s", key, got[key], want)
		}
	}
	d.Market, d.Zone = "SHFE", "Asia/Shanghai"
	p.Roll, p.Settle = p.Settle, p.Roll
	for _, mode := range []string{"manual", "immediate"} {
		p.Publish = pointPlan{Mode: mode}
		got, err = scheduleInstants(d, p)
		if _, exists := got["publish"]; err != nil || exists || len(got) != 3 ||
			got["roll"].Format(time.RFC3339) != "2026-03-08T07:00:00Z" {
			t.Errorf("unexpected %s publication deadline: %v, %v", mode, got, err)
		}
	}
}

func TestScheduleInstantsRejectInvalidPlans(t *testing.T) {
	d := marketDates{"SIMX", rollZone, "2026-11-01", "2026-11-02"}
	manual := pointPlan{Mode: "manual"}
	early, late := pointPlan{"timed", "10:00", 0}, pointPlan{"timed", "11:00", 0}
	for _, p := range []dayPlan{
		{late, early, manual, manual},
		{late, manual, early, manual},
		{late, manual, manual, early},
		{manual, manual, late, early},
		{pointPlan{Mode: "immediate"}, manual, manual, manual},
		{manual, pointPlan{"manual", "10:00", 0}, manual, manual},
		{manual, manual, manual, pointPlan{"immediate", "", 1}},
		{manual, manual, manual, pointPlan{"timed", "10:00", 2}},
		{manual, manual, pointPlan{"timed", "1:00", 0}, manual},
		{manual, manual, manual, pointPlan{"timed", "01:15", 0}},
	} {
		var issue rollIssue
		if _, err := scheduleInstants(d, p); !errors.As(err, &issue) || issue.code != 400 {
			t.Errorf("expected refusal for %+v, got %v", p, err)
		}
	}
	d.Day = "2026-03-07"
	if _, err := scheduleInstants(d, dayPlan{manual, manual, manual, pointPlan{"timed", "02:10", 1}}); err == nil {
		t.Fatal("accepted a skipped local minute")
	}
	if at, err := scheduleInstants(d, dayPlan{manual, manual, manual, manual}); err != nil || len(at) != 0 {
		t.Errorf("manual commands acquired automatic deadlines: %v, %v", at, err)
	}
}
