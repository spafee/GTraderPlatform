package main

import (
	"encoding/json"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

type rollRead struct {
	Basis                                 rollBasis
	Key, Blocked, NaturalDay, BusinessDay string
	Items                                 []rollPlan
	Active                                bool
}

func rollGet(t *testing.T, c *clientFixture, market string) rollRead {
	t.Helper()
	var data rollRead
	r := c.call("GET", "rollover?market="+market, "", 200)
	if err := json.Unmarshal(r.Body.Bytes(), &data); err != nil || data.Key == "" || data.Basis.Market != market {
		t.Fatalf("rollover %s: %v %.250s", market, err, r.Body)
	}
	return data
}

func rollInput(s rollRead) map[string]any {
	return map[string]any{"market": s.Basis.Market, "day": s.Basis.Day, "next": s.Basis.Next, "key": s.Key, "mode": "manual", "reason": "核对离线开账"}
}

func TestRolloverGuards(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	current := rollGet(t, &c, "SIMX")
	b := current.Basis
	if current.Blocked == "" || current.BusinessDay != tradeDay || !opsDate(current.NaturalDay) || b.AccountDay != tradeDay || b.Previous != "2026-12-24" || b.Next != "2026-12-28" || b.SettlementDay != "" || b.Revision != 11 || b.Closing != nil {
		t.Fatalf("bad initial dates %+v", current)
	}
	c.call("POST", "rollover/plans", bulkBody(t, rollInput(current)), 409)
	remote := rollGet(t, &c, "sample:CFFEX")
	if remote.Blocked == "" || remote.Basis.Account != "" || remote.Basis.Next != b.Next || remote.Basis.Zone == rollZone {
		t.Fatal("cross-market data")
	}
	c.call("POST", "rollover/plans", bulkBody(t, rollInput(remote)), 400)
	c.call("GET", "rollover?market=sample:BOGUS", "", 404)
	viewer := clientFixture{t: t, r: c.r}
	viewer.signIn("viewer")
	viewer.call("POST", "rollover/plans", "{}", 403)
	in := rollInput(current)
	in["mode"], in["date"], in["clock"] = "auto", "2027-11-07", "01:15"
	c.call("POST", "rollover/plans", bulkBody(t, in), 400)
	in["date"], in["clock"] = "2027-03-14", "02:20"
	c.call("POST", "rollover/plans", bulkBody(t, in), 400)
	entry := map[string]any{"market": "SIMX", "day": tradeDay, "kind": "holiday", "version": 1, "reason": "独立日历"}
	c.call("POST", "rollover/calendar", bulkBody(t, entry), 409)
	entry["day"] = "2026-12-28"
	c.call("POST", "rollover/calendar", bulkBody(t, entry), 200)
	c.call("POST", "rollover/calendar", bulkBody(t, entry), 409)
	if rollGet(t, &c, "SIMX").Basis.Next != "" {
		t.Fatal("guessed missing session")
	}
	entry["version"], entry["day"], entry["kind"] = 0, "2026-12-30", "special"
	c.call("POST", "rollover/calendar", bulkBody(t, entry), 409)
	entry["day"] = "2026-12-29"
	c.call("POST", "rollover/calendar", bulkBody(t, entry), 200)
	if rollGet(t, &c, "SIMX").Basis.Next != "2026-12-29" || rollGet(t, &c, "sample:CFFEX").Basis.Next != "2026-12-28" {
		t.Fatal("calendar leaked between markets")
	}
	if _, err := db.Exec(t.Context(), "DELETE FROM manager_roll_calendar WHERE day='2026-12-26'"); err != nil {
		t.Fatal(err)
	}
	if rollGet(t, &c, "SIMX").Basis.Next != "" {
		t.Fatal("crossed missing day")
	}
}

func rollFixture(t *testing.T) (*pgxpool.Pool, clientFixture, clientFixture, rollRead) {
	t.Helper()
	if !useOfflineFixture(t) {
		t.Skip("requires independent simulator")
	}
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	seedRelease(t, &c, tradeDay)
	reviewer := clientFixture{t: t, r: c.r}
	reviewer.cookie = reviewer.call("POST", "login", `{"username":"releasecheck","password":"Release-Test1234"}`, 200).Result().Cookies()[0]
	s := rollGet(t, &c, "SIMX")
	if s.Blocked != "" || !s.Basis.Verified || s.Basis.SettlementDay != tradeDay || s.Basis.Closing == nil {
		t.Fatalf("unexpected release %+v", s)
	}
	return db, c, reviewer, s
}

const rollApprove = `{"decision":"approved","reason":"核实回执、截止和下一交易日"}`

func TestRolloverManual(t *testing.T) {
	db, c, reviewer, s := rollFixture(t)
	input := rollInput(s)
	input["key"] = "stale"
	c.call("POST", "rollover/plans", bulkBody(t, input), 409)
	body := bulkBody(t, rollInput(s))
	reviewer.call("POST", "rollover/plans", body, 403)
	c.call("POST", "rollover/plans", body, 200)
	c.call("POST", "rollover/plans", body, 409)
	queue := rollGet(t, &reviewer, "SIMX")
	if len(queue.Items) != 1 || !queue.Active {
		t.Fatal("missing review")
	}
	review := "rollover/plans/" + queue.Items[0].ID + "/review"
	c.call("POST", review, rollApprove, 403)
	reviewer.call("POST", review, rollApprove, 200)
	reviewer.call("POST", review, rollApprove, 409)
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	current := rollGet(t, &c, "SIMX")
	b := current.Basis
	if b.Day != "2026-12-28" || b.AccountDay != b.Day || b.Previous != tradeDay || b.Active != 11 || b.Opening == nil || *b.Opening != s.Basis.Closing.rollBook || b.Opening.Available != 99999898 || b.Opening.PriceTicks != 99 || current.BusinessDay != tradeDay || current.Active || current.Items[0].State != "done" || current.Items[0].Executor != "releasecheck" || b.Continuity == "" || current.Blocked == "" {
		t.Fatalf("unexpected post-roll %+v", current)
	}
	if _, err := db.Exec(t.Context(), "UPDATE manager_roll_openings SET equity=equity+1,available=available+1"); err == nil {
		t.Fatal("opening mutable")
	}
	if _, err := db.Exec(t.Context(), "UPDATE manager_roll_parameters SET effective='2026-12-27'"); err == nil {
		t.Fatal("authoritative revision mutable")
	}

	// A separately settled, valid next-day source still begins from its own
	// clean opening. Do not treat a fresh generation as carried inventory.
	c.call("POST", "rollover/calendar", `{"market":"SIMX","day":"2026-12-29","kind":"workday","version":0,"reason":"下一营业日"}`, 200)
	w := c.call("POST", "platform/capture", `{"day":"2026-12-28","reason":"独立次日结算"}`, 200)
	var source platformRecord
	if err := json.Unmarshal(w.Body.Bytes(), &source); err != nil || source.Evidence == nil {
		t.Fatal("missing next-day source", err)
	}
	terms := releaseCommand{Day: b.Day, Cutoff: source.Evidence.Cutoff, Generation: source.Evidence.Generation, Reason: "次日独立核账"}
	req := c.call("POST", "release/request", bulkBody(t, terms), 200)
	var batch struct{ ID string }
	if err := json.Unmarshal(req.Body.Bytes(), &batch); err != nil || batch.ID == "" {
		t.Fatal("missing next-day batch", err)
	}
	ok := true
	terms.ID, terms.Approve = batch.ID, &ok
	reviewer.call("POST", "release/review", bulkBody(t, terms), 200)
	terms.Approve = nil
	c.call("POST", "release/submit", bulkBody(t, terms), 200)
	reset := rollGet(t, &c, "SIMX")
	if !reset.Basis.Verified || reset.Basis.Next != "2026-12-29" || !strings.Contains(reset.Blocked, "期初资金") {
		t.Fatalf("lost discontinuity %+v", reset)
	}
	c.call("POST", "rollover/plans", bulkBody(t, rollInput(reset)), 409)
}

func TestRolloverScheduler(t *testing.T) {
	for _, scenario := range []struct{ name, change, issue string }{
		{"once", "", ""},
		{"changed-projection", "UPDATE manager_trade_order_facts SET status='pending' WHERE source='platform'", "未决"},
		{"revoked-reviewer", "UPDATE manager_users SET enabled=false WHERE username='releasecheck'", "失去所需授权"},
	} {
		t.Run(scenario.name, func(t *testing.T) {
			db, c, reviewer, s := rollFixture(t)
			in := rollInput(s)
			zone, _ := time.LoadLocation(rollZone)
			future := time.Now().In(zone).AddDate(0, 0, 2)
			in["mode"], in["date"], in["clock"] = "auto", future.Format(time.DateOnly), "12:00"
			c.call("POST", "rollover/plans", bulkBody(t, in), 200)
			plan := rollGet(t, &reviewer, "SIMX").Items[0]
			if plan.ScheduledAt == nil || plan.ScheduledAt.In(zone).Hour() != 12 {
				t.Fatal("wrong market time")
			}
			reviewer.call("POST", "rollover/plans/"+plan.ID+"/review", rollApprove, 200)
			if err := runRollovers(t.Context(), db); err != nil {
				t.Fatal(err)
			}
			if rollGet(t, &c, "SIMX").Items[0].State != "scheduled" {
				t.Fatal("executed too early")
			}
			if scenario.change != "" {
				if _, err := db.Exec(t.Context(), scenario.change); err != nil {
					t.Fatal(err)
				}
			}
			if _, err := db.Exec(t.Context(), "UPDATE manager_roll_plans SET scheduled_at=clock_timestamp()-interval '1 second'"); err != nil {
				t.Fatal(err)
			}
			results := make(chan error, 3)
			for range 3 {
				go func() { results <- runRollovers(t.Context(), db) }()
			}
			for range 3 {
				if err := <-results; err != nil {
					t.Fatal(err)
				}
			}
			output := rollGet(t, &c, "SIMX")
			result := output.Items[0]
			if result.Executor != "scheduler/SIMX" || result.ExecutedAt == nil || output.Active {
				t.Fatal(result)
			}
			if scenario.issue != "" {
				if result.State != "frozen" || output.Basis.Opening != nil || output.Basis.Day != tradeDay || !strings.Contains(result.Outcome, scenario.issue) {
					t.Fatalf("projection change missed %+v", result)
				}
			} else if result.State != "done" || output.Basis.Opening == nil {
				t.Fatalf("not applied %+v", result)
			}
			var count int
			if err := db.QueryRow(t.Context(), "SELECT count(*) FROM manager_audit WHERE action='执行交易日切换'").Scan(&count); err != nil || count != 1 {
				t.Fatal("repeated", count, err)
			}
		})
	}
}
