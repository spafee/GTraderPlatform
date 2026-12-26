package main

import (
	"context"
	"errors"
	"sort"
	"strconv"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
)

func (in runOperation) grants() []string {
	switch in.Action {
	case "approve":
		return []string{"review"}
	case "resolve", "cutoff", "roll", "settle", "publish":
		return []string{"settlement.write", "platform.run"}
	}
	return nil
}

// Plan/recalculation intake is atomic. The caller supplies the exact set
// shown to the operator; no dynamic filters or "all" are expanded here.
func (s scheduleService) intake(c *gin.Context, keys []string, call func(context.Context, pgx.Tx, string, int) (string, error)) {
	if len(keys) < 1 || len(keys) > portfolioLimit {
		fail(c, 400, "请明确选择 1 至 200 条账簿")
		return
	}
	order := make([]int, len(keys))
	seen := map[string]bool{}
	for i, key := range keys {
		if !streamPattern.MatchString(key) || seen[key] {
			fail(c, 400, "组合账簿无效或重复")
			return
		}
		seen[key] = true
		order[i] = i
	}
	sort.Slice(order, func(i, j int) bool { return keys[order[i]] < keys[order[j]] })
	ctx := c.Request.Context()
	ids := make([]string, len(keys))
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		var n int
		if e := tx.QueryRow(ctx, "SELECT count(*) FROM manager_portfolio WHERE stream=ANY($1::text[])", keys).Scan(&n); e != nil {
			return e
		}
		if n != len(keys) {
			return dailyError("组合账簿已变化")
		}
		for _, i := range order {
			id, e := call(ctx, tx, actor(c).Username, i)
			if e != nil {
				return e
			}
			ids[i] = id
		}
		return nil
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, gin.H{"ids": ids})
}
func (s scheduleService) portfolioPlans(c *gin.Context) {
	var in struct{ Items []planProposal }
	if !readBody(c, &in) {
		return
	}
	keys := make([]string, len(in.Items))
	for i, q := range in.Items {
		if q.Enabled == nil || !*q.Enabled || q.Binding == nil || q.Rates == nil || !validText(q.Reason, 200) || (q.Scope != "daily" && q.Scope != "special") {
			fail(c, 400, "请逐项核对计划、费率快照和原因")
			return
		}
		keys[i] = q.Market
	}
	s.intake(c, keys, func(ctx context.Context, tx pgx.Tx, user string, i int) (string, error) {
		var id string
		err := proposePlan(ctx, tx, user, in.Items[i], &id)
		return id, err
	})
}
func (s scheduleService) portfolioRevisions(c *gin.Context) {
	var in struct{ Items []revisionInput }
	if !readBody(c, &in) {
		return
	}
	keys := make([]string, len(in.Items))
	for i, q := range in.Items {
		keys[i] = q.Market
	}
	s.intake(c, keys, func(ctx context.Context, tx pgx.Tx, user string, i int) (string, error) {
		return requestRevision(ctx, tx, user, in.Items[i])
	})
}

type portfolioTarget struct {
	Stream string `json:"stream"`
	ID     string `json:"id"`
}
type operationResult struct {
	portfolioTarget
	Accepted bool   `json:"accepted"`
	Detail   string `json:"detail"`
}

// Decisions are bound to immutable object IDs paired with the stream, never
// to "latest". Separate transactions keep one stale ledger from preventing
// progress on another. Only a worker can send a registered command.
func (s scheduleService) portfolioOperations(c *gin.Context) {
	var in struct {
		Items                           []portfolioTarget
		Kind, Action, Mode, Due, Reason string
	}
	if !readBody(c, &in) {
		return
	}
	if len(in.Items) < 1 || len(in.Items) > portfolioLimit || !validText(in.Reason, 200) || in.Kind != "revision" && (in.Mode != "" || in.Due != "") {
		fail(c, 400, "请核对操作范围和原因")
		return
	}
	var grants []string
	var check string
	a := revisionAction{Action: in.Action, Mode: in.Mode, Due: in.Due, Reason: in.Reason}
	run := runOperation{Action: in.Action, Reason: in.Reason}
	switch in.Kind {
	case "plan":
		if in.Action == "approved" || in.Action == "rejected" {
			grants = []string{"review"}
		}
		check = "SELECT 1 FROM manager_market_versions WHERE market=$1 AND id=$2::text::bigint"
	case "run":
		grants = run.grants()
		check = "SELECT 1 FROM manager_market_runs WHERE market=$1 AND id=$2::text::bigint"
	case "revision":
		grants = a.grants()
		check = "SELECT 1 FROM manager_revision_jobs WHERE market=$1 AND id=$2::text::bigint"
	}
	if len(grants) == 0 {
		fail(c, 400, "组合操作无效")
		return
	}
	for _, g := range grants {
		if !actor(c).Can(g) {
			fail(c, 403, "没有组合操作权限")
			return
		}
	}
	seen := map[string]bool{}
	for _, t := range in.Items {
		n, e := strconv.ParseInt(t.ID, 10, 64)
		if e != nil || n < 1 || strconv.FormatInt(n, 10) != t.ID || !streamPattern.MatchString(t.Stream) || seen[t.Stream] {
			fail(c, 400, "请选择不重复的组合账簿及明确的批次号")
			return
		}
		seen[t.Stream] = true
	}
	user, ctx := actor(c).Username, c.Request.Context()
	results := make([]operationResult, len(in.Items))
	for i, t := range in.Items {
		var stale string
		err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
			var one int
			if e := tx.QueryRow(ctx, check+" AND EXISTS(SELECT FROM manager_portfolio WHERE stream=$1)", t.Stream, t.ID).Scan(&one); e != nil {
				return e
			}
			switch in.Kind {
			case "plan":
				return reviewPlan(ctx, tx, user, t.ID, planReview{Decision: in.Action, Reason: in.Reason})
			case "run":
				return operateRun(ctx, tx, user, t.ID, run, grants)
			default:
				var e error
				stale, e = actRevision(ctx, tx, user, t.ID, a)
				return e
			}
		})
		result := operationResult{portfolioTarget: t, Accepted: err == nil && stale == "", Detail: stale}
		if err != nil {
			var issue rollIssue
			var conflict *pgconn.PgError
			switch {
			case errors.As(err, &issue):
				result.Detail = issue.reason
			case errors.Is(err, pgx.ErrNoRows):
				result.Detail = "账簿与批次不匹配"
			case errors.As(err, &conflict) && (conflict.Code == "40001" || conflict.Code == "40P01" || conflict.Code == "23505"):
				result.Detail = "批次已变化，请刷新核对"
			default:
				result.Detail = "结果待核对，请查阅原批次及操作日志，禁止重发"
			}
		}
		results[i] = result
	}
	c.JSON(200, gin.H{"results": results})
}
