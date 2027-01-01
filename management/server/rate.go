package main

import (
	_ "embed"
	"errors"
	"fmt"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed rate.sql
var rateSchema string

type rateService struct{ db *pgxpool.Pool }

func registerRates(r *gin.RouterGroup, db *pgxpool.Pool) {
	api := r.Group("/rates", require("accounts.read"), require("rates.read"))
	service := rateService{db}
	api.GET("", service.list)
	api.POST("/trial", service.trial)
	api.POST("", require("rates.write"), service.propose)
	api.POST("/:id/review", require("review"), service.review)
}

type rateBatch struct {
	ID             string     `json:"id"`
	At             time.Time  `json:"at"`
	Proposer       string     `json:"proposer"`
	Reason         string     `json:"reason"`
	State          string     `json:"state"`
	Reviewer       string     `json:"reviewer"`
	DecisionReason string     `json:"decisionReason"`
	ReviewedAt     *time.Time `json:"reviewedAt"`
	Rules          []rateRule `json:"rules"`
}

// No partially visible batches: a reviewer must see every row being decided.
const rateVisible = ` FROM manager_rate_batches b
 WHERE ($1::boolean OR NOT EXISTS (
    SELECT 1 FROM manager_rate_rules r LEFT JOIN manager_accounts a ON r.scope='account' AND a.id=r.target
    WHERE r.batch_id=b.id AND (r.scope IN ('counter','master') OR (r.scope='group' AND NOT (r.target=ANY(coalesce($2::text[],'{}')))) OR
      (r.scope='account' AND (a.id IS NULL OR NOT (a.group_name=ANY(coalesce($2::text[],'{}')) OR a.id=ANY(coalesce($3::text[],'{}'))))))))`

const rateColumns = `SELECT b.id::text,b.proposed_at,b.proposer,b.reason,b.state,b.reviewer,b.decision_reason,b.reviewed_at,
 (SELECT jsonb_agg(r.rule ORDER BY seq) FROM manager_rate_rules r WHERE r.batch_id=b.id)`

func (s rateService) list(c *gin.Context) {
	focus, ok := approvalFocus(c)
	if !ok {
		return
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	state, kind, q := c.Query("state"), c.Query("kind"), strings.TrimSpace(c.Query("q"))
	if state != "" && state != "pending" && state != "approved" && state != "rejected" || kind != "" && kind != "margin" && kind != "fee" || q != "" && !validText(q, 80) {
		fail(c, 400, "筛选条件无效")
		return
	}
	const where = rateVisible + ` AND ($4::text='' OR b.state=$4) AND ($7::bigint=0 OR b.id=$7)
 AND EXISTS(SELECT FROM manager_rate_rules r WHERE r.batch_id=b.id AND ($5::text='' OR r.kind=$5)
 AND ($6::text='' OR strpos(lower(concat_ws(' ',r.target,b.proposer,b.reason,r.currency,r.rule->>'instrument')),lower($6))>0))`
	ctx := c.Request.Context()
	args := append(actor(c).scopeArgs(), state, kind, q, focus)
	var total int
	var rows []rateBatch
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		if err := tx.QueryRow(ctx, "SELECT count(*)"+where, args...).Scan(&total); err != nil {
			return err
		}
		result, err := tx.Query(ctx, rateColumns+where+" ORDER BY b.id DESC LIMIT $8 OFFSET $9", append(args, size, offset)...)
		if err != nil {
			return err
		}
		rows, err = pgx.CollectRows(result, pgx.RowToStructByPos[rateBatch])
		return err
	})
	if err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{"items": rows, "total": total})
}

func rateFailure(c *gin.Context, err error) {
	var issue rateIssue
	if errors.As(err, &issue) {
		fail(c, issue.status, err.Error())
		return
	}
	internal(c, err)
}

func (s rateService) propose(c *gin.Context) {
	var in struct {
		Rules  []rateRule `json:"rules"`
		Reason string     `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	if !validText(in.Reason, 200) || len(in.Rules) == 0 || len(in.Rules) > 50 {
		fail(c, 400, "需填写申请原因，每批 1 至 50 条规则")
		return
	}
	p := actor(c)
	ctx := c.Request.Context()
	var id string
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		// A pending selector has a single proposed successor. Serialize creation
		// of these small administrative batches to avoid duplicate version races.
		if _, err := tx.Exec(ctx, "LOCK TABLE manager_rate_rules IN SHARE ROW EXCLUSIVE MODE"); err != nil {
			return err
		}
		if err := tx.QueryRow(ctx, `INSERT INTO manager_rate_batches(proposer,reason) VALUES($1,$2) RETURNING id::text`, p.Username, in.Reason).Scan(&id); err != nil {
			return err
		}
		seen := map[string]bool{}
		for i, r := range in.Rules {
			if err := r.checkWrite(ctx, tx, p); err != nil {
				return fmt.Errorf("第 %d 行: %w", i+1, err)
			}
			key := rateIdentity(r)
			if seen[key] {
				return rateBad("同批规则的选择条件与起始日不可重复")
			}
			seen[key] = true
			var version int
			var pending bool
			err := tx.QueryRow(ctx, `SELECT COALESCE(max(version) FILTER(WHERE state='approved'),0),COALESCE(bool_or(state='pending'),false)
    FROM manager_rate_rules r JOIN manager_rate_batches b ON b.id=r.batch_id WHERE selector=$1::jsonb`, key).Scan(&version, &pending)
			if err != nil {
				return err
			}
			if pending || version != r.Version {
				return rateIssue{409, fmt.Sprintf("第 %d 行有待复核申请或版本已变化，请刷新后核对", i+1)}
			}
			r.Version++
			in.Rules[i] = r
			_, err = tx.Exec(ctx, `INSERT INTO manager_rate_rules(batch_id,seq,kind,scope,target,currency,starts,selector,version,rule)
      VALUES($1::text::bigint,$2,$3,$4,$5,$6,$7::text::date,$8::jsonb,$9,$10)`, id, i, r.Kind, r.Scope, r.Target, r.Currency, r.Start, key, r.Version, r)
			if err != nil {
				return err
			}
		}
		return audit(ctx, tx, p.Username, "提交费率申请", id, in.Reason, nil, gin.H{"state": "pending", "rules": in.Rules})
	})
	if err != nil {
		rateFailure(c, err)
		return
	}
	c.JSON(200, gin.H{"id": id})
}

func (s rateService) review(c *gin.Context) {
	var in struct {
		Decision string `json:"decision"`
		Reason   string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	in.Reason = strings.TrimSpace(in.Reason)
	if err != nil || id < 1 || !validText(in.Reason, 200) || in.Decision != "approved" && in.Decision != "rejected" {
		fail(c, 400, "请核对申请编号、复核结果和意见")
		return
	}
	p, ctx := actor(c), c.Request.Context()
	err = pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		rows, err := tx.Query(ctx, rateColumns+rateVisible+" AND b.id=$4 FOR UPDATE OF b", append(p.scopeArgs(), id)...)
		if err != nil {
			return err
		}
		batch, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[rateBatch])
		if errors.Is(err, pgx.ErrNoRows) {
			return rateIssue{404, "申请不存在或超出账户范围"}
		}
		if err != nil {
			return err
		}
		if batch.State != "pending" {
			return rateIssue{409, "申请已处理，请刷新"}
		}
		if p.Username == batch.Proposer {
			return rateIssue{403, "申请人不能复核本人的申请"}
		}
		for _, r := range batch.Rules {
			if !p.AllAccounts && r.Scope != "group" && r.Scope != "account" {
				return rateIssue{403, "全局费率需要全部账户范围"}
			}
			if in.Decision == "approved" {
				if err := r.checkWrite(ctx, tx, p); err != nil {
					return err
				}
			}
		}
		_, err = tx.Exec(ctx, `UPDATE manager_rate_batches SET state=$2,reviewer=$3,decision_reason=$4,reviewed_at=clock_timestamp() WHERE id=$1`, id, in.Decision, p.Username, in.Reason)
		if err != nil {
			return err
		}
		return audit(ctx, tx, p.Username, "复核费率申请", batch.ID, in.Reason, gin.H{"state": batch.State}, gin.H{"state": in.Decision, "proposer": batch.Proposer, "reviewer": p.Username, "rules": batch.Rules})
	})
	if err != nil {
		rateFailure(c, err)
		return
	}
	c.JSON(200, gin.H{"ok": true})
}
