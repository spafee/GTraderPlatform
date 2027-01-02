package main

import (
	"context"
	"crypto/sha256"
	_ "embed"
	"encoding/hex"
	"encoding/json"
	"errors"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed risk.sql
var riskSchema string

type riskService struct{ db *pgxpool.Pool }

func registerRisk(r *gin.RouterGroup, db *pgxpool.Pool) {
	api := r.Group("/risk", require("accounts.read"), require("trades.read"), require("funds.read"), require("risk.read"))
	svc := riskService{db}
	api.GET("/watch", svc.watch)
	api.POST("/cases", require("risk.write"), svc.propose)
	api.POST("/cases/:id/review", require("review"), svc.review)
}

func riskFail(c *gin.Context, err error) {
	var issue riskProblem
	var db *pgconn.PgError
	switch {
	case errors.As(err, &issue):
		fail(c, issue.code, issue.msg)
	case errors.As(err, &db) && (db.Code == "23505" || db.Code == "40001" || db.Code == "40P01"):
		fail(c, 409, "已有同类待审申请或观察数据已变更，请刷新核对")
	default:
		internal(c, err)
	}
}

const riskWhere = ` FROM manager_risk_cases r WHERE r.source=$1 AND r.day=$2::text::date AND r.scope=$3 AND r.target=$4 AND r.currency=$5`

// A benchmark can be used for offline comparison only. It is never read by
// trade admission or treated as evidence that Risk has applied the change.
func (q riskScope) observe(ctx context.Context, tx pgx.Tx, p principal, lock bool) (riskSnapshot, error) {
	snap := riskSnapshot{riskScope: q, Positions: []riskPosition{}}
	members, err := q.members(ctx, tx, p, lock)
	if err != nil {
		return snap, err
	}
	snap.Members = members
	ids := make([]string, len(members))
	for i, m := range members {
		ids[i] = m.ID
	}
	if err = snap.funds(ctx, tx, ids); err != nil {
		return snap, err
	}
	if err = snap.trades(ctx, tx, ids); err != nil {
		return snap, err
	}
	rows, err := tx.Query(ctx, "SELECT DISTINCT ON(metric) metric,threshold,version"+riskWhere+" AND state='approved' AND kind='limit' ORDER BY metric,version DESC", q.args()...)
	if err != nil {
		return snap, err
	}
	defer rows.Close()
	for rows.Next() {
		var key, value string
		var version int
		if err := rows.Scan(&key, &value, &version); err != nil {
			return snap, err
		}
		m := snap.metric(key)
		if m == nil {
			continue
		}
		m.Limit, m.Version = value, version
		if m.exact != nil {
			cmp := m.exact.Cmp(riskDecimal(value))
			breached := m.Min && cmp < 0 || !m.Min && cmp > 0
			m.Breach = &breached
		}
	}
	if err := rows.Err(); err != nil {
		return snap, err
	}
	data, err := json.Marshal(snap)
	if err != nil {
		return snap, err
	}
	fingerprint := sha256.Sum256(data)
	snap.Revision = hex.EncodeToString(fingerprint[:])
	return snap, nil
}

type riskAction struct {
	Kind      string `json:"kind"`
	Metric    string `json:"metric"`
	Threshold string `json:"threshold"`
	Version   int    `json:"version"`
	Contract  string `json:"contract"`
	Side      string `json:"side"`
	Lots      int    `json:"lots"`
	Restore   string `json:"restore,omitempty"`
}

type riskCase struct {
	ID string `json:"id"`
	riskAction
	Observation    riskSnapshot     `json:"observation"`
	Proposer       string           `json:"proposer"`
	Reason         string           `json:"reason"`
	ProposedAt     time.Time        `json:"proposedAt"`
	State          string           `json:"state"`
	Reviewer       string           `json:"reviewer"`
	DecisionReason string           `json:"decisionReason"`
	ReviewedAt     *time.Time       `json:"reviewedAt"`
	PublishStatus  string           `json:"publishStatus"`
	ReceiptStatus  string           `json:"receiptStatus"`
	Desk           []deskRiskStatus `json:"desk,omitempty"`
}

// Validate every historical member against today's authorization, including
// subjects that left a shared group after an application was recorded.
const riskVisible = ` AND ($6::boolean OR NOT EXISTS (
 SELECT FROM jsonb_array_elements(r.observation->'members') m
 LEFT JOIN manager_accounts a ON a.id=m->>'id'
 WHERE a.id IS NULL OR NOT (a.group_name=ANY(coalesce($7::text[],'{}')) OR a.id=ANY(coalesce($8::text[],'{}')))))`

const riskSelect = `SELECT r.id::text,r.kind,r.metric,r.threshold,r.version,r.contract,r.side,r.lots,coalesce(r.restore_id::text,''),r.observation,
 r.proposer,r.reason,r.proposed_at,r.state,r.reviewer,r.decision_reason,r.reviewed_at,r.publish_status,r.receipt_status,` + deskStatusSQL

func (s riskService) watch(c *gin.Context) {
	focus, ok := approvalFocus(c)
	if !ok {
		return
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	day := c.Query("day")
	if day == "" {
		day = tradeDay
	}
	q := riskScope{c.DefaultQuery("source", "simulation"), day, c.DefaultQuery("scope", "account"), c.Query("target"), c.DefaultQuery("currency", "CNY")}
	state := c.Query("state")
	if state != "" && state != "pending" && state != "approved" && state != "rejected" {
		fail(c, 400, "审批状态无效")
		return
	}
	var observed riskSnapshot
	var total int
	var items []riskCase
	p, ctx := actor(c), c.Request.Context()
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var err error
		observed, err = q.observe(ctx, tx, p, false)
		if err != nil {
			return err
		}
		args := append(append(q.args(), p.scopeArgs()...), state, focus)
		const where = riskWhere + riskVisible + " AND ($9::text='' OR r.state=$9) AND ($10::bigint=0 OR r.id=$10)"
		if err := tx.QueryRow(ctx, "SELECT count(*)"+where, args...).Scan(&total); err != nil {
			return err
		}
		rows, err := tx.Query(ctx, riskSelect+where+" ORDER BY r.id DESC LIMIT $11 OFFSET $12", append(args, size, offset)...)
		if err != nil {
			return err
		}
		items, err = pgx.CollectRows(rows, pgx.RowToStructByPos[riskCase])
		return err
	})
	if err != nil {
		riskFail(c, err)
		return
	}
	c.JSON(200, gin.H{"tradeDay": tradeDay, "snapshot": observed, "items": items, "total": total})
}

var riskThreshold = regexp.MustCompile(`^-?(0|[1-9][0-9]{0,19})(\.[0-9]{1,8})?$`)
var riskKinds = []string{"limit", "warning", "noOpen", "noBuy", "noSell", "closeOnly", "freeze", "manual", "liquidate", "deskPause", "deskCloseOnly", "deskNoBuy", "deskNoSell", "deskLoss", "deskResume"}

func (a riskAction) validate(p principal, snap *riskSnapshot) error {
	if a.Kind == "deskResume" && !validRestore(a.Restore) || a.Kind != "deskResume" && a.Restore != "" {
		return riskInvalid("请核对要解除的限制编号")
	}
	if strings.HasPrefix(a.Kind, "desk") && (snap.Source != "simulation" || snap.Day != tradeDay || len(snap.Members) == 0 || len(snap.Members) > 200) {
		return riskInvalid("仅限当前模拟交易日的 1 至 200 个账户")
	}
	if !slices.Contains(riskKinds, a.Kind) {
		return riskInvalid("请选择管理限额或处置建议")
	}
	if a.Kind == "limit" {
		m := snap.metric(a.Metric)
		if m == nil || m.Key == "pnl" || !riskThreshold.MatchString(a.Threshold) {
			return riskInvalid("请核对指标和十进制限额")
		}
		if m.Version != a.Version {
			return riskProblem{409, "限额版本已变化，请刷新"}
		}
		n := riskDecimal(a.Threshold)
		if !m.Min && n.Sign() < 0 || m.Unit == "%" && m.Key != "risk" && n.Cmp(riskDecimal("100")) > 0 {
			return riskInvalid("上限须为非负数，比例上限不能超过 100%（风险度除外）")
		}
		if (m.Unit == "手" || strings.HasPrefix(m.Unit, "笔")) && !n.IsInt() {
			return riskInvalid("手数与笔数上限必须是整数")
		}
	} else if a.Kind == "deskLoss" {
		if a.Metric != "" || a.Version != 0 || !riskThreshold.MatchString(a.Threshold) || riskDecimal(a.Threshold).Sign() <= 0 {
			return riskInvalid("每户亏损限额须为正数")
		}
	} else if a.Metric != "" || a.Version != 0 || a.Threshold != "" {
		return riskInvalid("处置建议不应同时变更限额")
	}
	if a.Kind == "liquidate" {
		if !p.Can("risk.liquidate") {
			return riskProblem{403, "缺少强平专项授权"}
		}
		if snap.Scope != "account" || !snap.position(a.Contract, a.Side, a.Lots) {
			return riskInvalid("强平建议必须选择本账户已观察的合约方向，手数不得超过样本持仓")
		}
	} else if a.Contract != "" || a.Side != "" || a.Lots != 0 {
		return riskInvalid("非强平建议不接受仓位参数")
	}
	return nil
}

func (s riskService) propose(c *gin.Context) {
	var in struct {
		riskScope
		riskAction
		Revision string `json:"revision"`
		Reason   string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	if !validText(in.Reason, 200) || in.Revision == "" {
		fail(c, 400, "请在获取当前观察数据后填写申请原因")
		return
	}
	p, ctx := actor(c), c.Request.Context()
	var id string
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		snapshot, err := in.riskScope.observe(ctx, tx, p, true)
		if err != nil {
			return err
		}
		if snapshot.Revision != in.Revision {
			return riskProblem{409, "风险观察截止或版本已变化，请重新核对"}
		}
		if err := in.riskAction.validate(p, &snapshot); err != nil {
			return err
		}
		if err := in.riskAction.deskTargets(ctx, tx, p, snapshot, ""); err != nil {
			return err
		}
		if in.Kind == "limit" {
			in.Version++
		}
		args := append(in.riskScope.args(), in.Kind, in.Metric, in.Threshold, in.Version, in.Contract, in.Side, in.Lots, snapshot, snapshot.Revision, p.Username, in.Reason, in.Restore)
		err = tx.QueryRow(ctx, `INSERT INTO manager_risk_cases(source,day,scope,target,currency,kind,metric,threshold,version,contract,side,lots,observation,revision,proposer,reason,restore_id)
   VALUES($1,$2::text::date,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,nullif($17::text,'')::bigint) RETURNING id::text`, args...).Scan(&id)
		if err != nil {
			return err
		}
		return audit(ctx, tx, p.Username, "提交风险申请", in.Target, in.Reason, nil, gin.H{"case": id, "request": in.riskAction, "scope": in.riskScope, "state": "pending", "publish": "frozen", "receipt": "unavailable"})
	})
	if err != nil {
		riskFail(c, err)
		return
	}
	c.JSON(200, gin.H{"id": id, "state": "pending", "publishStatus": "frozen", "receiptStatus": "unavailable"})
}

func (s riskService) review(c *gin.Context) {
	var in struct {
		riskScope
		Reason   string `json:"reason"`
		Decision string `json:"decision"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	if err != nil || id < 1 || !validText(in.Reason, 200) || in.Decision != "approved" && in.Decision != "rejected" {
		fail(c, 400, "请核对申请编号、复核意见和决定")
		return
	}
	p, ctx := actor(c), c.Request.Context()
	err = pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		snapshot, err := in.riskScope.observe(ctx, tx, p, true)
		if err != nil {
			return err
		}
		args := append(append(in.riskScope.args(), p.scopeArgs()...), id)
		rows, err := tx.Query(ctx, riskSelect+riskWhere+riskVisible+" AND r.id=$9 FOR UPDATE OF r", args...)
		if err != nil {
			return err
		}
		item, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[riskCase])
		if errors.Is(err, pgx.ErrNoRows) {
			return riskProblem{404, "申请不存在或超出数据范围"}
		}
		if err != nil {
			return err
		}
		if item.State != "pending" {
			return riskProblem{409, "已复核的申请不能再次处理"}
		}
		if item.Proposer == p.Username {
			return riskProblem{403, "申请人不得自审"}
		}
		if item.Kind == "liquidate" && !p.Can("risk.liquidate") {
			return riskProblem{403, "复核强平建议需要专项授权"}
		}
		if in.Decision == "approved" {
			if snapshot.Revision != item.Observation.Revision {
				return riskProblem{409, "观察依据已变化，只能驳回并重新申请"}
			}
			proposal := item.riskAction
			if proposal.Kind == "limit" {
				proposal.Version--
			}
			if err := proposal.validate(p, &snapshot); err != nil {
				return err
			}
		}
		_, err = tx.Exec(ctx, `UPDATE manager_risk_cases SET state=$2,reviewer=$3,decision_reason=$4,reviewed_at=clock_timestamp() WHERE id=$1`, id, in.Decision, p.Username, in.Reason)
		if err != nil {
			return err
		}
		if in.Decision == "approved" {
			if err := item.riskAction.deskTargets(ctx, tx, p, snapshot, item.ID); err != nil {
				return err
			}
		}
		return audit(ctx, tx, p.Username, "复核风险申请", in.Target, in.Reason, gin.H{"state": "pending"}, gin.H{"case": item.ID, "request": item.riskAction, "scope": in.riskScope, "state": in.Decision, "reviewer": p.Username, "publish": "frozen", "receipt": "unavailable"})
	})
	if err != nil {
		riskFail(c, err)
		return
	}
	c.JSON(200, gin.H{"state": in.Decision, "publishStatus": "frozen", "receiptStatus": "unavailable"})
}
