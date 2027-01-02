package main

import (
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/marketwire"
)

// Only the private, newly started supervisor may receive this fixture's commands.
func startScheduleBridge(t *testing.T, flags ...string) {
	t.Helper()
	startPacedBridge(t, false, flags...)
}
func startPacedBridge(t *testing.T, stress bool, flags ...string) {
	t.Helper()
	t.Setenv("MANAGER_MARKET_SOCKET", "")
	source, bin := os.Getenv("MANAGER_MARKET_SOURCE"), os.Getenv("MANAGER_MARKET_BRIDGE")
	if source == "" || bin == "" {
		t.Skip("set MANAGER_MARKET_SOURCE and MANAGER_MARKET_BRIDGE for the offline market simulator")
	}
	if !filepath.IsAbs(source) || !filepath.IsAbs(bin) {
		t.Fatal("market test executables require absolute paths")
	}
	dir := platformTestDir(t)
	socket := filepath.Join(dir, "market.sock")
	cmd := exec.Command(bin, append([]string{"-store", dir, "-source", source}, flags...)...)
	cmd.Env = []string{"TZ=UTC", "LANG=C"}
	if stress {
		cmd.Env = append(cmd.Env, "GTRADER_MANAGER_STRESS=1")
	}
	cmd.Stderr = os.Stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	exited := make(chan struct{})
	go func() { _ = cmd.Wait(); close(exited) }()
	t.Cleanup(func() {
		select {
		case <-exited:
			t.Errorf("market bridge exited unexpectedly: %v", cmd.ProcessState)
		default:
			_ = cmd.Process.Kill()
			<-exited
		}
	})
	deadline := time.After(10 * time.Second)
	for !marketwire.Connected(socket) {
		select {
		case <-exited:
			t.Fatal("market bridge stopped before readiness")
		case <-deadline:
			t.Fatal("private market socket unavailable")
		case <-time.After(10 * time.Millisecond):
		}
	}
	t.Setenv("MANAGER_MARKET_SOCKET", socket)
}

type scheduleSnapshot struct {
	Market    string
	Connected bool
	Versions  []clockVersion
	Runs      []clockRun
}

func scheduleRead(s *clientFixture, market string) scheduleSnapshot {
	s.t.Helper()
	var out scheduleSnapshot
	w := s.call("GET", "market-schedule?market="+market, "", 200)
	if err := json.Unmarshal(w.Body.Bytes(), &out); err != nil || !out.Connected || out.Market != market {
		s.t.Fatalf("schedule %s: %v %.250s", market, err, w.Body)
	}
	for _, v := range out.Versions {
		if v.Market != market {
			s.t.Fatalf("foreign plan in %s: %+v", market, v)
		}
	}
	for _, r := range out.Runs {
		if r.Market != market {
			s.t.Fatalf("foreign batch in %s: %+v", market, r)
		}
	}
	return out
}

func TestMarketScheduleBridge(t *testing.T) {
	db := testDB(t)
	startScheduleBridge(t)
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.call("GET", "market-schedule", "", 401)
	admin.signIn("admin")
	reviewer := dailyReviewer(t, &admin)
	seedDaily(t, db, &admin, &reviewer)
	const sh, ny = "SHFE", "SIMX"
	const d24, d25, d28 = "2026-12-24", "2026-12-25", "2026-12-28"
	requests := map[string]string{}
	plan := func(market, day, scope string, p dayPlan) string {
		t.Helper()
		body := dailyBody(t, &admin, market, day, scope, "", true, p)
		reviewer.call("POST", "market-schedule/plans", body, 403)
		req := admin.call("POST", "market-schedule/plans", body, 200)
		for _, v := range scheduleRead(&reviewer, market).Versions {
			if v.State == "pending" && v.Day == day && v.Scope == scope && v.Plan == p {
				path := "market-schedule/plans/" + v.ID + "/review"
				admin.call("POST", path, rollApprove, 403)
				reviewer.call("POST", path, rollApprove, 200)
				reviewer.call("POST", path, rollApprove, 409)
				requests[v.ID] = req.Header().Get("X-Request-ID")
				return v.ID
			}
		}
		t.Fatalf("missing pending plan %s %s", market, day)
		return ""
	}
	run := func(market, day string, done ...string) clockRun {
		t.Helper()
		for _, r := range scheduleRead(&admin, market).Runs {
			if r.Day != day {
				continue
			}
			want := map[string]string{"cutoff": "waiting", "roll": "waiting", "settle": "waiting", "publish": "waiting"}
			for _, step := range done {
				want[step] = "done"
			}
			for step, state := range want {
				if r.Steps[step] != state {
					t.Fatalf("%s %s expected %s=%s, got %+v", market, day, step, state, r)
				}
			}
			return r
		}
		t.Fatalf("missing batch %s %s", market, day)
		return clockRun{}
	}
	action := func(s *clientFixture, r clockRun, op string, status int) {
		t.Helper()
		s.call("POST", "market-schedule/runs/"+r.ID+"/action",
			bulkBody(t, map[string]string{"action": op, "reason": "核对离线批次"}), status)
	}
	tick := func(market, instant string) {
		t.Helper()
		at, err := time.Parse(time.RFC3339, instant)
		if err != nil {
			t.Fatal(err)
		}
		if err = tickMarket(t.Context(), db, market, at); err != nil {
			t.Fatalf("tick %s %s: %v", market, instant, err)
		}
	}
	timed := func(hm string) pointPlan { return pointPlan{Mode: "timed", Clock: hm} }
	manual := pointPlan{Mode: "manual"}
	daily := plan(sh, d24, "daily", dayPlan{timed("15:00"), timed("15:10"), timed("15:05"), manual})
	special := plan(sh, d25, "special", dayPlan{timed("10:00"), timed("10:05"), timed("10:10"), pointPlan{Mode: "immediate"}})
	plan(ny, d24, "daily", dayPlan{manual, manual, manual, timed("14:30")})

	// An approved, manually released batch can remain pending across rolls.
	tick(sh, "2026-12-24T14:59:59+08:00")
	if r := run(sh, d24); r.Version != daily || r.Next != d25 {
		t.Fatalf("special plan replaced the wrong batch: %+v", r)
	}
	tick(sh, "2026-12-24T15:00:00+08:00")
	run(sh, d24, "cutoff")
	tick(sh, "2026-12-24T15:05:00+08:00")
	first := run(sh, d24, "cutoff", "settle")
	admin.call("GET", "audit/trace?requestId=bad", "", 400)
	trace := admin.call("GET", "audit/trace?requestId="+requests[daily], "", 200)
	var result struct {
		Items []struct {
			Origin, Batch, Command, Market string
			Received                       bool
		}
	}
	if err := json.Unmarshal(trace.Body.Bytes(), &result); err != nil || len(result.Items) != 2 {
		t.Fatal(trace.Body.String())
	}
	for _, item := range result.Items {
		if !item.Received || item.Command == "" || item.Origin != "plan-"+daily || item.Batch != "run-"+first.ID || item.Market != sh {
			t.Fatal(item)
		}
	}
	if first.Evidence == "" || first.Settler == "" || first.ActiveDay != d24 {
		t.Fatalf("missing independent settlement evidence: %+v", first)
	}
	if first.Statement == nil || first.Rates.Current.OpenFee != "3.16" || first.Rates.Current.SettlementMargin != "150.00" || first.ActiveVersion != first.Rates.Next.Version || first.Statement.Balance != first.Statement.Equity {
		t.Fatal("missing daily statement", first)
	}
	action(&admin, first, "publish", 409)
	action(&admin, first, "approve", 403)
	action(&reviewer, first, "approve", 200)
	action(&reviewer, first, "publish", 403)
	tick(sh, "2026-12-24T15:10:00+08:00")
	if r := run(sh, d24, "cutoff", "settle", "roll"); r.ActiveDay != d25 || r.Reviewer != "releasecheck" {
		t.Fatalf("roll lost the pending publication: %+v", r)
	}

	// A second owner uses New York wall time and can publish before its roll.
	other := run(ny, d24)
	action(&admin, other, "roll", 409)
	action(&admin, other, "settle", 409)
	for _, op := range []string{"cutoff", "settle"} {
		action(&admin, other, op, 200)
		tick(ny, "2026-12-24T14:00:00-05:00")
	}
	other = run(ny, d24, "cutoff", "settle")
	action(&reviewer, other, "approve", 200)
	action(&admin, other, "publish", 409)
	tick(ny, "2026-12-24T14:29:59-05:00")
	run(ny, d24, "cutoff", "settle")
	tick(ny, "2026-12-24T14:30:00-05:00")
	if r := run(ny, d24, "cutoff", "settle", "publish"); r.ActiveDay != d24 || r.Evidence != other.Evidence {
		t.Fatalf("timed publication changed the active day or evidence: %+v", r)
	}
	action(&admin, other, "roll", 200)
	tick(ny, "2026-12-24T14:31:00-05:00")
	run(ny, d24, "cutoff", "settle", "publish", "roll")

	// Roll a second time before publishing the first day's verified prefix.
	tick(sh, "2026-12-25T10:00:00+08:00")
	tick(sh, "2026-12-25T10:05:00+08:00")
	if r := run(sh, d25, "cutoff", "roll"); r.Version != special || r.Next != d28 || r.ActiveDay != d28 {
		t.Fatalf("special clocks or weekend roll lost: %+v", r)
	}
	checkRevisionBoundary(t, db, sh, d28, false)
	tick(sh, "2026-12-25T10:10:00+08:00")
	run(sh, d25, "cutoff", "roll")
	run(sh, d24, "cutoff", "settle", "roll")
	action(&admin, first, "publish", 200)
	tick(sh, "2026-12-25T10:11:00+08:00")
	published := run(sh, d24, "cutoff", "settle", "roll", "publish")
	before, err1 := strconv.ParseUint(first.Fills, 10, 64)
	after, err2 := strconv.ParseUint(published.Fills, 10, 64)
	if err1 != nil || err2 != nil || before == 0 || after <= before || published.ActiveDay != d28 ||
		published.Evidence != first.Evidence || published.Generation != first.Generation {
		t.Fatalf("late publication rewound the market or changed the prefix: %+v -> %+v", first, published)
	}
	tick(sh, "2026-12-25T10:12:00+08:00")
	tick(sh, "2026-12-25T10:13:00+08:00")
	second := run(sh, d25, "cutoff", "roll", "settle")
	if !strings.Contains(second.Evidence, "|segments=2|") || second.Generation == first.Generation {
		t.Fatalf("post-cutoff tail missing from next settlement: %+v", second)
	}
	action(&reviewer, second, "approve", 200)
	tick(sh, "2026-12-25T10:13:00+08:00")
	last := run(sh, d25, "cutoff", "roll", "settle", "publish")
	checkRevisionBoundary(t, db, sh, d25, true)
	if last.Statement == nil || last.Statement.Opening != first.Statement.Balance || last.Statement.PreviousLots != first.Statement.ClosingLots ||
		last.Rates.Current.Version != first.Rates.Next.Version || last.Rates.Current.RiskMargin != "180.00" || last.Rates.Current.SettlementMargin != "176.40" {
		t.Fatal("missing daily carry or stale rate", last)
	}
	// A late publication is valid against its original owner receipt. A gap
	// in the segment chain or a calendar date with no such owner is not.
	if err := pgx.BeginFunc(t.Context(), db, func(tx pgx.Tx) error {
		var rec marketwire.Receipt
		if err := tx.QueryRow(t.Context(), "SELECT response FROM manager_market_intents WHERE run=$1::text::bigint AND step='publish'", last.ID).Scan(&rec); err != nil {
			return err
		}
		if _, err := verifyOwner(t.Context(), tx, last, rec); err != nil {
			return err
		}
		for i := range 3 {
			invalid := rec
			switch i {
			case 0:
				invalid.ActiveDay = "2026-12-26"
			case 1:
				invalid.ActiveVersion = first.Rates.Next.Version
				invalid.ActiveDay = last.Day
			case 2:
				detail, _ := rec.Settlement()
				invalid.Evidence = strings.Replace(rec.Evidence, "first="+strconv.FormatInt(detail.First, 10), "first="+rec.Generation, 1)
				invalid.Evidence = strings.Replace(invalid.Evidence, "segments=2", "segments=1", 1)
				if _, valid := invalid.Settlement(); !valid {
					t.Fatal("malformed test")
				}
			}
			if _, err := verifyOwner(t.Context(), tx, last, invalid); err == nil {
				t.Fatal("accepted inconsistent owner state", i)
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	var count int
	if e := db.QueryRow(t.Context(), "SELECT count(*) FROM manager_daily_closings").Scan(&count); e != nil || count != 3 {
		t.Fatal("not exactly one closing per approval", count, e)
	}
	if _, e := db.Exec(t.Context(), "DELETE FROM manager_daily_closings"); e == nil {
		t.Fatal("overwritable daily history")
	}
}
