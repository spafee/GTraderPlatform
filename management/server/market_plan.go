package main

import (
	"context"
	"encoding/json"
	"errors"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

var marketSteps = []string{"cutoff", "roll", "settle", "publish"}

// The last confirmed roll determines the next trading day. Nothing in the
// manager advances the owner's day based on civil midnight or wall time.
func nextPlan(ctx context.Context, tx pgx.Tx, m string) (clockRun, clockRun, error) {
	var last, planned clockRun
	err := tx.QueryRow(ctx, `SELECT data FROM manager_market_runs WHERE market=$1 AND NOT superseded ORDER BY day DESC LIMIT 1`, m).Scan(&last)
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		return last, planned, err
	}
	day := last.Next
	if last.ID != "" && last.Steps["roll"] != "done" {
		if last.Steps["cutoff"] != "waiting" {
			return last, last, nil
		}
		day = last.Day
	}
	var start string
	err = tx.QueryRow(ctx, `SELECT coalesce(min(day)::text,'') FROM manager_market_versions WHERE market=$1 AND enabled AND state='active'`, m).Scan(&start)
	if err != nil {
		return last, planned, err
	}
	if last.ID == "" {
		day = start
	}
	if last.Steps["cutoff"] == "waiting" {
		var prior bool
		if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT 1 FROM manager_market_runs WHERE market=$1 AND NOT superseded AND day<$2::date)`, m, day).Scan(&prior); err != nil {
			return last, planned, err
		}
		if !prior && start != "" && start < day {
			day = start
		}
	}
	if day == "" {
		return last, planned, nil
	}
	// A daily change with a future start must not erase the preceding days.
	// Only explicitly approved versions are eligible. A disabled special
	// removes its override and falls back to that day's daily version.
	v, err := scanClock(tx.QueryRow(ctx, versionCols+`WHERE market=$1 AND
 ((scope='special' AND state='active' AND enabled AND day=$2::date)
 OR (scope='daily' AND state IN ('active','archived') AND day<=$2::date))
 ORDER BY (scope='special') DESC,reviewed_at DESC,id DESC LIMIT 1`, m, day))
	if errors.Is(err, pgx.ErrNoRows) || err == nil && !v.Enabled {
		return last, planned, nil
	}
	if err != nil {
		return last, planned, err
	}
	d, err := scheduleDates(ctx, tx, m, day)
	if err != nil {
		return last, planned, err
	}
	if v.Zone != d.Zone || v.Day == day && v.Next != d.Next {
		return last, planned, rollIssue{409, "时区或下一交易日已变化，需重新复核计划"}
	}
	due, err := scheduleInstants(d, v.Plan)
	if err != nil {
		return last, planned, err
	}
	if last.Version == v.ID && last.Day == day {
		if d != last.marketDates {
			return last, planned, rollIssue{409, "交易日历已变化，需重新复核计划"}
		}
		return last, last, nil
	}
	planned = clockRun{marketDates: d, Binding: v.Binding, Version: v.ID, Plan: v.Plan, Due: due, Proposer: v.Proposer, PlanReviewer: v.Reviewer,
		Steps: map[string]string{}, At: map[string]time.Time{}, Actors: map[string]string{}}
	for _, step := range marketSteps {
		planned.Steps[step] = "waiting"
	}
	if v.Binding == nil {
		planned.Detail = "仅保存时点，申请绑定账户和合约后才能执行"
	} else if d.Day == v.Day {
		planned.Rates = v.Rates
	} else if err = refreshNextRates(ctx, tx, &planned); err != nil {
		return last, planned, err
	}
	return last, planned, nil
}

func planNextRun(ctx context.Context, tx pgx.Tx, m string) error {
	last, next, err := nextPlan(ctx, tx, m)
	if err != nil {
		return err
	}
	if next.ID != "" {
		if next.Binding != nil && next.Rates == nil && next.Steps["cutoff"] == "waiting" {
			if err = refreshNextRates(ctx, tx, &next); err != nil {
				return err
			}
			if last.Detail != next.Detail || next.Rates != nil {
				return next.save(ctx, tx)
			}
		}
		return nil
	}
	if last.Steps["cutoff"] == "waiting" {
		if _, err = tx.Exec(ctx, "UPDATE manager_market_runs SET superseded=true WHERE id=$1::text::bigint", last.ID); err != nil {
			return err
		}
	}
	if next.Version == "" {
		return nil
	}
	err = tx.QueryRow(ctx, `INSERT INTO manager_market_runs(market,day,version,data) VALUES($1,$2::date,$3::text::bigint,'{}') RETURNING id::text`, m, next.Day, next.Version).Scan(&next.ID)
	if err != nil {
		return err
	}
	return next.save(ctx, tx)
}

func (r clockRun) stepIn(state string) string {
	for _, step := range marketSteps {
		if r.Steps[step] == state {
			return step
		}
	}
	return ""
}

// Roll and settlement can progress independently. Their shared status text
// must not lose an unresolved step's warning when the other one succeeds.
func (r *clockRun) progress(step, state string) {
	r.Steps[step] = state
	r.Deferred = ""
	if r.stepIn("frozen") == "" {
		r.Detail = ""
	}
}

func lockedRun(ctx context.Context, tx pgx.Tx, id string) (r clockRun, err error) {
	var market string
	err = tx.QueryRow(ctx, "SELECT market FROM manager_market_runs WHERE id=$1::text::bigint", id).Scan(&market)
	if err != nil {
		return
	}
	if err = scheduleLock(ctx, tx, market); err != nil {
		return
	}
	err = tx.QueryRow(ctx, `SELECT data FROM manager_market_runs WHERE id=$1::text::bigint AND NOT superseded FOR UPDATE`, id).Scan(&r)
	return
}

type runOperation struct{ Action, Reason string }

func (s scheduleService) action(c *gin.Context) {
	id, ok := idOf(c)
	if !ok {
		return
	}
	var in runOperation
	if !readBody(c, &in) {
		return
	}
	if !validText(in.Reason, 200) {
		fail(c, 400, "请填写操作原因")
		return
	}
	grants := in.grants()
	if len(grants) == 0 {
		fail(c, 400, "未知的调度操作")
		return
	}
	for _, g := range grants {
		if !actor(c).Can(g) {
			fail(c, 403, "没有此操作的权限")
			return
		}
	}
	s.apply(c, func(ctx context.Context, tx pgx.Tx, user string) error {
		return operateRun(ctx, tx, user, id, in, grants)
	})
}

func operateRun(ctx context.Context, tx pgx.Tx, user string, id string, in runOperation, grants []string) error {
	r, err := lockedRun(ctx, tx, id)
	if err != nil {
		return err
	}
	if err = checkOperator(ctx, tx, user, grants...); err != nil {
		return err
	}
	before, err := json.Marshal(r)
	if err != nil {
		return err
	}
	if r.Rates == nil || r.Binding == nil {
		return dailyError("没有可执行的已批费率，须核对计划后再操作")
	}
	if in.Action == "approve" || in.Action == "settle" || in.Action == "publish" {
		busy, e := revisionBusy(ctx, tx, r.Market)
		if e != nil {
			return e
		}
		if busy {
			return dailyError("更正已锁定当前账簿，请先确认原回执或完成更正")
		}
	}
	frozen := r.stepIn("frozen")
	switch step := in.Action; step {
	case "resolve":
		if frozen == "" {
			return rollIssue{409, "没有待查证的冻结步骤"}
		}
		for _, k := range marketSteps {
			if r.Steps[k] == "frozen" {
				r.Actors["resolve."+k] = user
				r.Steps[k] = "queued"
			}
		}
		r.Detail = "只查原回执，不重发"
		r.Deferred = ""
	case "approve":
		if user == r.Proposer || user == r.Settler {
			return rollIssue{403, "申请人或结算执行人不能复核本批次"}
		}
		if !r.ready("approve") || r.Steps["publish"] != "waiting" {
			return rollIssue{409, "结算未完成或已复核"}
		}
		r.Reviewer = user
		r.At["approve"] = time.Now().UTC()
	default:
		if step == "publish" && user == r.Reviewer {
			return rollIssue{403, "复核人不能执行人工上场"}
		}
		if r.mode(step) != "manual" || r.Steps[step] != "waiting" || !r.ready(step) {
			return rollIssue{409, "请核对前置步骤、上场复核及执行模式"}
		}
		r.progress(step, "queued")
		r.Actors[step] = user
	}
	if err = r.save(ctx, tx); err != nil {
		return err
	}
	return audit(ctx, tx, user, "分市场操作 "+in.Action, r.target(), in.Reason, json.RawMessage(before), r)
}
