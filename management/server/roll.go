package main

import (
	_ "embed"
	"errors"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed roll.sql
var rollSchema string

type rollService struct{ db *pgxpool.Pool }

func registerRollover(g *gin.RouterGroup, db *pgxpool.Pool) {
	api := g.Group("/rollover", entireScope, require("accounts.read"), require("trades.read"), require("funds.read"), require("settlement.read"))
	svc := rollService{db}
	api.GET("", svc.overview)
	api.POST("/calendar", require("settlement.write"), svc.calendar)
	api.POST("/plans", require("settlement.write"), svc.request)
	api.POST("/plans/:id/review", require("review"), svc.review)
}

type rollIssue struct {
	code   int
	reason string
}

func (e rollIssue) Error() string { return e.reason }
func rollFail(c *gin.Context, err error) {
	var issue rollIssue
	var db *pgconn.PgError
	switch {
	case errors.As(err, &issue):
		fail(c, issue.code, issue.reason)
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 404, "未找到该市场、日期或申请")
	case errors.As(err, &db) && (db.Code == "23505" || db.Code == "40001" || db.Code == "40P01"):
		fail(c, 409, "已有申请或记录已变化，请刷新核对")
	default:
		internal(c, err)
	}
}

type rollPlan struct {
	ID             string     `json:"id"`
	Basis          rollBasis  `json:"basis"`
	ScheduledAt    *time.Time `json:"scheduledAt"`
	Proposer       string     `json:"proposer"`
	ProposedAt     time.Time  `json:"proposedAt"`
	Reason         string     `json:"reason"`
	Reviewer       string     `json:"reviewer"`
	ReviewedAt     *time.Time `json:"reviewedAt"`
	DecisionReason string     `json:"decisionReason"`
	State          string     `json:"state"`
	Executor       string     `json:"executor"`
	ExecutedAt     *time.Time `json:"executedAt"`
	Outcome        string     `json:"outcome"`
}

const rollPlans = `SELECT id::text,basis,scheduled_at,proposer,proposed_at,reason,reviewer,reviewed_at,decision_reason,state,executor,executed_at,outcome FROM manager_roll_plans`

func (s rollService) overview(c *gin.Context) {
	focus, ok := approvalFocus(c)
	if !ok {
		return
	}
	n, offset, ok := pageParams(c)
	if !ok {
		return
	}
	market := c.DefaultQuery("market", "SIMX")
	out := gin.H{}
	ctx := c.Request.Context()
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		basis, err := readRollBasis(ctx, tx, market, false)
		if err != nil {
			return err
		}
		zone, err := time.LoadLocation(basis.Zone)
		if err != nil {
			return err
		}
		local := time.Now().In(zone)
		out["local"], out["utc"], out["naturalDay"], out["businessDay"] = local.Format(time.RFC3339), local.UTC().Format(time.RFC3339), local.Format(time.DateOnly), tradeDay
		out["basis"], out["blocked"] = basis, basis.block()
		out["key"], err = basis.key()
		if err != nil {
			return err
		}
		rows, err := tx.Query(ctx, `SELECT code FROM manager_ops_exchange ORDER BY code`)
		if err != nil {
			return err
		}
		out["samples"], err = pgx.CollectRows(rows, pgx.RowTo[string])
		if err != nil || market != "SIMX" {
			return err
		}
		var count int
		var active bool
		if err = tx.QueryRow(ctx, `SELECT count(*) FILTER (WHERE $1::bigint=0 OR id=$1),
 count(*) FILTER (WHERE state IN ('pending','scheduled'))>0 FROM manager_roll_plans`, focus).Scan(&count, &active); err != nil {
			return err
		}
		out["total"], out["active"] = count, active
		rows, err = tx.Query(ctx, rollPlans+" WHERE ($1::bigint=0 OR id=$1) ORDER BY manager_roll_plans.id DESC LIMIT $2 OFFSET $3", focus, n, offset)
		if err != nil {
			return err
		}
		items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[rollPlan])
		if err != nil {
			return err
		}
		for i := range items {
			items[i].Reason = auditText(items[i].Reason)
			items[i].DecisionReason = auditText(items[i].DecisionReason)
		}
		out["items"] = items
		return nil
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, out)
}

func (s rollService) calendar(c *gin.Context) {
	var in struct {
		rollDay
		Market string `json:"market"`
		Reason string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	if in.Market != "SIMX" || !opsDate(in.Day) || in.Version < 0 || (in.Kind != "workday" && in.Kind != "special" && in.Kind != "holiday") || !validText(in.Reason, 200) {
		fail(c, 400, "请选择 SIMX 未来日期、日历类型并填写原因")
		return
	}
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		var day string
		if err := tx.QueryRow(ctx, "SELECT day::text FROM manager_roll_state WHERE market='SIMX' FOR UPDATE").Scan(&day); err != nil {
			return err
		}
		var last string
		var active bool
		if err := tx.QueryRow(ctx, `SELECT max(day)::text,EXISTS(SELECT FROM manager_roll_plans WHERE state IN ('pending','scheduled')) FROM manager_roll_calendar`).Scan(&last, &active); err != nil {
			return err
		}
		if active || in.Day <= day || in.Day > nextNatural(last) {
			return rollIssue{409, "仅可连续维护当前交易日后的日历，存在待复核或待执行计划时禁止变更"}
		}
		var before *rollDay
		if in.Version > 0 {
			before = &rollDay{Day: in.Day, Version: in.Version}
			if err := tx.QueryRow(ctx, `SELECT kind FROM manager_roll_calendar WHERE day=$1 AND version=$2`, in.Day, in.Version).Scan(&before.Kind); err != nil {
				if errors.Is(err, pgx.ErrNoRows) {
					return rollIssue{409, "日历已变化，请刷新核对"}
				}
				return err
			}
			if _, err := tx.Exec(ctx, "UPDATE manager_roll_calendar SET kind=$2,version=version+1 WHERE day=$1", in.Day, in.Kind); err != nil {
				return err
			}
		} else if _, err := tx.Exec(ctx, "INSERT INTO manager_roll_calendar(day,kind) VALUES($1,$2)", in.Day, in.Kind); err != nil {
			return err
		}
		in.Version++
		return audit(ctx, tx, actor(c).Username, "维护日切日历", "SIMX/"+in.Day, in.Reason, before, in.rollDay)
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, in.rollDay)
}

func (s rollService) request(c *gin.Context) {
	var in struct {
		Market string `json:"market"`
		Key    string `json:"key"`
		Day    string `json:"day"`
		Next   string `json:"next"`
		Mode   string `json:"mode"`
		Date   string `json:"date"`
		Clock  string `json:"clock"`
		Reason string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	if in.Market != "SIMX" || !opsDate(in.Day) || !opsDate(in.Next) || in.Key == "" || !validText(in.Reason, 200) {
		fail(c, 400, "请核对 SIMX 交易日、目标日及申请原因")
		return
	}
	var scheduled *time.Time
	if in.Mode == "auto" {
		at, err := marketInstant(rollZone, in.Date, in.Clock)
		if err != nil || !at.After(time.Now()) {
			fail(c, 400, "请指定未来的纽约当地时间，不能处于夏令时重复或跳过的时刻")
			return
		}
		scheduled = &at
	} else if in.Mode != "manual" || in.Clock != "" || in.Date != "" {
		fail(c, 400, "请核对执行方式和计划时间")
		return
	}
	ctx, user := c.Request.Context(), actor(c).Username
	var id string
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		basis, err := readRollBasis(ctx, tx, in.Market, true)
		if err != nil {
			return err
		}
		if reason := basis.block(); reason != "" {
			return rollIssue{409, reason}
		}
		key, err := basis.key()
		if err != nil {
			return err
		}
		if key != in.Key || in.Day != basis.Day || in.Next != basis.Next {
			return rollIssue{409, "交易日、日历或结算凭据已变化，请刷新"}
		}
		err = tx.QueryRow(ctx, `INSERT INTO manager_roll_plans(day,next_day,basis,scheduled_at,proposer,reason) VALUES($1,$2,$3,$4,$5,$6) RETURNING id::text`, basis.Day, basis.Next, basis, scheduled, user, in.Reason).Scan(&id)
		if err != nil {
			return err
		}
		return audit(ctx, tx, user, "申请交易日切换", "SIMX/"+id, in.Reason, nil, gin.H{"basis": basis, "scheduledAt": scheduled, "state": "pending"})
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, gin.H{"id": id, "state": "pending"})
}

func (s rollService) review(c *gin.Context) {
	var in struct {
		Decision string `json:"decision"`
		Reason   string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	if err != nil || id <= 0 || (in.Decision != "approved" && in.Decision != "rejected") || !validText(in.Reason, 200) {
		fail(c, 400, "请核对申请、决定及复核意见")
		return
	}
	ctx, user := c.Request.Context(), actor(c).Username
	var result string
	err = pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		basis, err := readRollBasis(ctx, tx, "SIMX", true)
		if err != nil {
			return err
		}
		rows, err := tx.Query(ctx, rollPlans+" WHERE id=$1 FOR UPDATE", id)
		if err != nil {
			return err
		}
		item, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[rollPlan])
		if err != nil {
			return err
		}
		if item.State != "pending" {
			return rollIssue{409, "此申请已处理"}
		}
		if item.Proposer == user {
			return rollIssue{403, "不能复核本人提交的日切申请"}
		}
		result = "rejected"
		if in.Decision == "approved" {
			result = "scheduled"
			if item.ScheduledAt != nil && !item.ScheduledAt.After(time.Now()) {
				return rollIssue{409, "已过计划时间，请驳回并重新申请"}
			}
		}
		// Immediate plans are completed by executeRoll in this transaction.
		item.Reviewer, item.DecisionReason = user, in.Reason
		if result == "scheduled" && item.ScheduledAt == nil {
			result, err = executeRoll(ctx, tx, basis, item, user)
			return err
		}
		if result == "scheduled" {
			msg, err := checkRoll(ctx, tx, basis, item)
			if err != nil {
				return err
			}
			if msg != "" {
				return rollIssue{409, msg + "，请驳回后重新核对"}
			}
		}
		if _, err = tx.Exec(ctx, `UPDATE manager_roll_plans SET state=$2,reviewer=$3,reviewed_at=clock_timestamp(),decision_reason=$4 WHERE id=$1`, id, result, user, in.Reason); err != nil {
			return err
		}
		return audit(ctx, tx, user, "复核交易日切换", "SIMX/"+item.ID, in.Reason, gin.H{"state": "pending"}, gin.H{"state": result, "scheduledAt": item.ScheduledAt})
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, gin.H{"state": result})
}
