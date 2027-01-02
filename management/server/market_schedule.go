package main

import (
	"context"
	_ "embed"
	"errors"
	"os"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"gtrader/manager/internal/marketwire"
)

//go:embed market_schedule.sql
var marketScheduleSchema string

type scheduleService struct{ db *pgxpool.Pool }
type clockVersion struct {
	Binding *dailyBinding `json:"binding,omitempty"`
	Rates   *dailyRates   `json:"rates,omitempty"`
	ID      string        `json:"id"`
	marketDates
	Scope          string  `json:"scope"`
	Enabled        bool    `json:"enabled"`
	Plan           dayPlan `json:"plan"`
	Base           string  `json:"base"`
	State          string  `json:"state"`
	Proposer       string  `json:"proposer"`
	Reviewer       string  `json:"reviewer"`
	Reason         string  `json:"reason"`
	DecisionReason string  `json:"decisionReason"`
}

const versionCols = `SELECT id::text,market,zone,day::text,next_day::text,scope,enabled,plan,base,state,proposer,reviewer,reason,decision_reason,binding,rates FROM manager_market_versions `

func scanClock(row pgx.Row) (v clockVersion, err error) {
	err = row.Scan(&v.ID, &v.Market, &v.Zone, &v.Day, &v.Next, &v.Scope, &v.Enabled, &v.Plan, &v.Base, &v.State, &v.Proposer, &v.Reviewer, &v.Reason, &v.DecisionReason, &v.Binding, &v.Rates)
	return
}

type clockRun struct {
	Binding       *dailyBinding   `json:"binding,omitempty"`
	Rates         *dailyRates     `json:"rates,omitempty"`
	Statement     *dailyStatement `json:"statement,omitempty"`
	ActiveVersion string          `json:"activeVersion"`
	Available     string          `json:"available"`
	OwnerAt       time.Time       `json:"ownerAt"`
	ID            string          `json:"id"`
	marketDates
	Version      string               `json:"version"`
	Plan         dayPlan              `json:"plan"`
	Due          map[string]time.Time `json:"due"`
	Steps        map[string]string    `json:"steps"`
	At           map[string]time.Time `json:"at"`
	Actors       map[string]string    `json:"actors"`
	Proposer     string               `json:"proposer"`
	PlanReviewer string               `json:"planReviewer"`
	Settler      string               `json:"settler"`
	Reviewer     string               `json:"reviewer"`
	Detail       string               `json:"detail"`
	Deferred     string               `json:"deferred,omitempty"`
	Evidence     string               `json:"evidence"`
	Fills        string               `json:"fills"`
	Generation   string               `json:"generation"`
	ActiveDay    string               `json:"activeDay"`
}

func (r clockRun) target() string { return r.Market + "/" + r.Day + "/" + r.ID }
func (r clockRun) ready(step string) bool {
	switch step {
	case "cutoff":
		return true
	case "roll", "settle":
		return r.Steps["cutoff"] == "done"
	case "approve":
		return r.Steps["settle"] == "done" && r.Evidence != "" && r.Reviewer == ""
	case "publish":
		return r.Steps["settle"] == "done" && r.Evidence != "" && r.Reviewer != ""
	}
	return false
}
func (r clockRun) mode(step string) string {
	switch step {
	case "cutoff":
		return r.Plan.Cutoff.Mode
	case "roll":
		return r.Plan.Roll.Mode
	case "settle":
		return r.Plan.Settle.Mode
	case "publish":
		return r.Plan.Publish.Mode
	}
	return ""
}
func (r clockRun) save(ctx context.Context, tx pgx.Tx) error {
	_, err := tx.Exec(ctx, `UPDATE manager_market_runs SET data=$2,closed=$3 WHERE id=$1::text::bigint AND NOT superseded`, r.ID, r, r.Steps["roll"] == "done" && r.Steps["publish"] == "done")
	return err
}
func scheduleLock(ctx context.Context, tx pgx.Tx, market string) error {
	_, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(hashtextextended($1,475))", market)
	return err
}
func registerMarketSchedule(g *gin.RouterGroup, db *pgxpool.Pool) {
	group := g.Group("/market-schedule", entireScope, require("accounts.read"), require("funds.read"), require("trades.read"), require("settlement.read"), require("rates.read"))
	s := scheduleService{db}
	group.GET("", s.view)
	group.GET("/portfolio", s.portfolio)
	group.GET("/portfolio/families", s.familyClose)
	group.POST("/portfolio/families", s.familyClose)
	group.GET("/portfolio/period", require("report.read"), s.familyPeriod)
	group.GET("/portfolio/versions", require("report.read"), s.versionReport)
	group.POST("/portfolio", require("settlement.write"), require("platform.run"), s.registerPortfolio)
	group.POST("/portfolio/revisions", require("settlement.correct"), s.portfolioRevisions)
	group.POST("/portfolio/operations", s.portfolioOperations)
	group.POST("/portfolio/plans", require("settlement.write"), require("platform.run"), s.portfolioPlans)
	group.GET("/revisions", s.revisions)
	group.GET("/revisions/:id", s.revision)
	group.POST("/revisions/preview", require("settlement.correct"), s.previewRevision)
	group.POST("/revisions/:id/action", s.revisionAction)
	group.POST("/preview", require("settlement.write"), require("platform.run"), s.preview)
	group.POST("/plans", require("settlement.write"), require("platform.run"), s.propose)
	group.POST("/plans/:id/review", require("review"), s.review)
	group.POST("/runs/:id/action", s.action)
}
func idOf(c *gin.Context) (string, bool) {
	s := c.Param("id")
	n, err := strconv.ParseInt(s, 10, 64)
	if err != nil || n < 1 || strconv.FormatInt(n, 10) != s {
		fail(c, 400, "编号无效")
		return "", false
	}
	return s, true
}

// A posting queue is live per ledger, even when viewing a historical statement.
type postingQueue struct {
	Count  int    `json:"count"`
	Limit  int    `json:"limit"`
	Oldest string `json:"oldest"`
}

func postingBacklog(runs []clockRun) postingQueue {
	q := postingQueue{Limit: pendingMarketDays}
	for _, r := range runs {
		if r.awaitingPost() {
			q.Count++
			if q.Oldest == "" || r.Day < q.Oldest {
				q.Oldest = r.Day
			}
		}
	}
	return q
}

func (s scheduleService) view(c *gin.Context) {
	market := c.DefaultQuery("market", "SIMX")
	ctx := c.Request.Context()
	var markets []marketDates
	var warning string
	versions := []clockVersion{}
	runs := []clockRun{}
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{AccessMode: pgx.ReadOnly, IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		var err error
		markets, err = scheduleMarkets(ctx, tx)
		if err != nil {
			return err
		}
		venue, e := physicalMarket(ctx, tx, market)
		if e != nil {
			return e
		}
		found := false
		for _, d := range markets {
			if d.Market == venue && market != venue {
				d.Market = market
				markets = append(markets, d)
			}
			if d.Market == market {
				found = true
			}
		}
		if !found {
			return rollIssue{404, "找不到该市场"}
		}
		rows, err := tx.Query(ctx, versionCols+`WHERE market=$1 ORDER BY (state IN ('pending','active')) DESC,id DESC LIMIT 200`, market)
		if err != nil {
			return err
		}
		for rows.Next() {
			v, e := scanClock(rows)
			if e != nil {
				rows.Close()
				return e
			}
			versions = append(versions, v)
		}
		if err = rows.Err(); err != nil {
			return err
		}
		rows, err = tx.Query(ctx, `SELECT data FROM (
 SELECT day,data FROM manager_market_runs WHERE market=$1 AND NOT superseded AND NOT closed
 UNION ALL
 (SELECT day,data FROM manager_market_runs WHERE market=$1 AND NOT superseded AND closed ORDER BY day DESC LIMIT 40)
 ) batches ORDER BY day DESC`, market)
		if err != nil {
			return err
		}
		defer rows.Close()
		for rows.Next() {
			var r clockRun
			if err = rows.Scan(&r); err != nil {
				return err
			}
			runs = append(runs, r)
		}
		if err = rows.Err(); err != nil {
			return err
		}
		_, _, e = nextPlan(ctx, tx, market)
		var issue rollIssue
		if errors.As(e, &issue) {
			warning = issue.reason
			return nil
		}
		return e
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	backlog := postingBacklog(runs)
	if backlog.Count >= backlog.Limit {
		warning = "已有三批未上场，等待最早一批确认后再截止。" + warning
	}
	connected := marketwire.Connected(os.Getenv("MANAGER_MARKET_SOCKET"))
	c.JSON(200, gin.H{"markets": markets, "market": market, "versions": versions, "runs": runs, "connected": connected, "warning": warning, "backlog": backlog})
}
func checkOperator(ctx context.Context, tx pgx.Tx, user string, grants ...string) error {
	for _, grant := range append(grants, "rates.read") {
		err := releaseGrants(ctx, tx, user, grant)
		if errors.Is(err, pgx.ErrNoRows) || errors.Is(err, errRelease) {
			return rollIssue{403, "执行或复核权限已变化"}
		}
		if err != nil {
			return err
		}
	}
	return nil
}
func currentBase(ctx context.Context, tx pgx.Tx, v clockVersion) (string, error) {
	var base string
	err := tx.QueryRow(ctx, `SELECT id::text FROM manager_market_versions WHERE market=$1 AND scope=$2 AND (scope='daily' OR day=$3::date) AND state='active'`, v.Market, v.Scope, v.Day).Scan(&base)
	if errors.Is(err, pgx.ErrNoRows) {
		return "", nil
	}
	return base, err
}
func (s scheduleService) apply(c *gin.Context, f func(context.Context, pgx.Tx, string) error) {
	ctx := c.Request.Context()
	if err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error { return f(ctx, tx, actor(c).Username) }); err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, gin.H{"ok": true})
}

type planProposal struct {
	Market, Day, Scope, Reason, Base string
	Binding                          *dailyBinding
	Rates                            *dailyRates
	Enabled                          *bool
	Plan                             dayPlan
}

func (s scheduleService) propose(c *gin.Context) {
	var in planProposal
	if !readBody(c, &in) {
		return
	}
	if in.Enabled == nil || !validText(in.Reason, 200) || (in.Scope != "daily" && in.Scope != "special") || !opsCode.MatchString(in.Market) {
		fail(c, 400, "请核对市场、周期和原因")
		return
	}
	s.apply(c, func(ctx context.Context, tx pgx.Tx, user string) error {
		var id string
		return proposePlan(ctx, tx, user, in, &id)
	})
}

func proposePlan(ctx context.Context, tx pgx.Tx, user string, in planProposal, id *string) error {
	if err := scheduleLock(ctx, tx, in.Market); err != nil {
		return err
	}
	d, err := scheduleDates(ctx, tx, in.Market, in.Day)
	if err != nil {
		return err
	}
	if _, err = scheduleInstants(d, in.Plan); err != nil {
		return err
	}
	v := clockVersion{marketDates: d, Scope: in.Scope, Plan: in.Plan, Base: in.Base, Enabled: *in.Enabled, Proposer: user, Reason: in.Reason, State: "pending"}
	base, err := currentBase(ctx, tx, v)
	if err != nil {
		return err
	}
	if base != v.Base {
		return rollIssue{409, "计划版本已变化，请刷新"}
	}
	if v.Enabled && in.Binding != nil {
		if in.Rates == nil {
			return rollIssue{400, "请先预览两日费率"}
		}
		v.Binding, v.Rates = in.Binding, in.Rates
		if err = verifyDailyPlan(ctx, tx, v); err != nil {
			return err
		}
	} else if in.Rates != nil || in.Binding != nil {
		return rollIssue{400, "请核对账户绑定和费率预览"}
	}
	if v.Scope == "special" {
		var started bool
		if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT 1 FROM manager_market_runs WHERE market=$1 AND day=$2::date AND NOT superseded AND data->'steps'->>'cutoff'<>'waiting')`, v.Market, v.Day).Scan(&started); err != nil {
			return err
		}
		if started {
			return rollIssue{409, "此日已经开始执行，不能更换批次"}
		}
	}
	err = tx.QueryRow(ctx, `INSERT INTO manager_market_versions(market,zone,day,next_day,scope,enabled,plan,base,state,proposer,reason,binding,rates,request_id) VALUES($1,$2,$3::date,$4::date,$5,$6,$7,$8,'pending',$9,$10,$11,$12,$13) RETURNING id::text`, v.Market, v.Zone, v.Day, v.Next, v.Scope, v.Enabled, v.Plan, v.Base, user, v.Reason, v.Binding, v.Rates, requestID(ctx)).Scan(&v.ID)
	if err != nil {
		return err
	}
	*id = v.ID
	return audit(ctx, tx, user, "申请分市场时点", v.Market+"/"+v.ID, v.Reason, nil, v)
}

type planReview struct{ Decision, Reason string }

func (s scheduleService) review(c *gin.Context) {
	id, ok := idOf(c)
	if !ok {
		return
	}
	var in planReview
	if !readBody(c, &in) {
		return
	}
	if !validText(in.Reason, 200) || (in.Decision != "approved" && in.Decision != "rejected") {
		fail(c, 400, "请填写复核结论和原因")
		return
	}
	s.apply(c, func(ctx context.Context, tx pgx.Tx, user string) error {
		return reviewPlan(ctx, tx, user, id, in)
	})
}

func reviewPlan(ctx context.Context, tx pgx.Tx, user string, id string, in planReview) error {
	v, err := scanClock(tx.QueryRow(ctx, versionCols+"WHERE id=$1::text::bigint FOR UPDATE", id))
	if err != nil {
		return err
	}
	if v.Proposer == user {
		return rollIssue{403, "不能复核本人提交的计划"}
	}
	if v.State != "pending" {
		return rollIssue{409, "此计划已处理"}
	}
	if err = scheduleLock(ctx, tx, v.Market); err != nil {
		return err
	}
	if err = checkOperator(ctx, tx, user, "review"); err != nil {
		return err
	}
	before := v
	v.State = "rejected"
	v.Reviewer = user
	v.DecisionReason = in.Reason
	if in.Decision == "approved" {
		if err = verifyDailyPlan(ctx, tx, v); err != nil {
			return err
		}
		if v.Scope == "special" {
			var started bool
			if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT 1 FROM manager_market_runs WHERE market=$1 AND day>=$2::date AND NOT superseded AND data->'steps'->>'cutoff'<>'waiting')`, v.Market, v.Day).Scan(&started); err != nil {
				return err
			}
			if started {
				return rollIssue{409, "交易日已执行，请驳回过期申请"}
			}
		}
		if err = checkOperator(ctx, tx, v.Proposer, "settlement.write", "platform.run"); err != nil {
			return err
		}
		d, e := scheduleDates(ctx, tx, v.Market, v.Day)
		if e != nil {
			return e
		}
		if d != v.marketDates {
			return rollIssue{409, "日历或时区已变化，请重新申请"}
		}
		if _, e = scheduleInstants(d, v.Plan); e != nil {
			return e
		}
		base, e := currentBase(ctx, tx, v)
		if e != nil {
			return e
		}
		if base != v.Base {
			return rollIssue{409, "计划版本已变化"}
		}
		if base != "" {
			if _, e = tx.Exec(ctx, "UPDATE manager_market_versions SET state='archived' WHERE id=$1::text::bigint", base); e != nil {
				return e
			}
		}
		v.State = "active"
	}
	if _, err = tx.Exec(ctx, "UPDATE manager_market_versions SET state=$2,reviewer=$3,decision_reason=$4,reviewed_at=clock_timestamp() WHERE id=$1::text::bigint", id, v.State, user, in.Reason); err != nil {
		return err
	}
	if v.State == "active" {
		if err = planNextRun(ctx, tx, v.Market); err != nil {
			return err
		}
	}
	return audit(ctx, tx, user, "复核分市场时点", v.Market+"/"+id, in.Reason, before, v)
}
