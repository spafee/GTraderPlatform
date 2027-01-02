package main

import (
	"context"
	_ "embed"
	"errors"
	"maps"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed policy.sql
var policySchema string

type policyService struct{ db *pgxpool.Pool }

func registerPolicy(g *gin.RouterGroup, db *pgxpool.Pool) {
	s := policyService{db}
	api := g.Group("/policy", entireScope, require("monitor.read"))
	api.GET("", s.list)
	for _, kind := range []struct{ path, setting, label string }{{"/market-lots", "maxLots", "市场单笔手数上限"}, {"/market-risk", "riskAlert", "市场风险度预警线"}} {
		rules := marketRuleService{s, kind.setting, kind.label}
		group := api.Group(kind.path, require("reference.read"))
		group.GET("", rules.listRules)
		group.POST("", require("system.write"), rules.submitRule)
		group.POST("/:id/review", require("review"), rules.reviewRule)
	}
	api.POST("/versions", require("system.write"), s.submit)
	api.POST("/versions/:id/review", require("review"), s.review)
	api.GET("/versions/:id/export", require("system.write"), s.export)
}

type policyVersion struct {
	ID             string       `json:"id"`
	Domain         string       `json:"domain"`
	Version        int64        `json:"version"`
	Previous       int64        `json:"previous"`
	Source         int64        `json:"source"`
	Action         string       `json:"action"`
	Config         policyConfig `json:"config"`
	Before         policyConfig `json:"before"`
	Proposer       string       `json:"proposer"`
	ProposedAt     time.Time    `json:"proposedAt"`
	Reason         string       `json:"reason"`
	State          string       `json:"state"`
	Reviewer       string       `json:"reviewer"`
	ReviewedAt     *time.Time   `json:"reviewedAt"`
	DecisionReason string       `json:"decisionReason"`
	Effect         string       `json:"effect"`
}

const policySelect = `SELECT id::text,domain,version,previous,source,action,config,before_config,proposer,proposed_at,reason,state,reviewer,reviewed_at,decision_reason,effect FROM manager_policy_versions`

func policyFail(c *gin.Context, err error) {
	var issue policyIssue
	var db *pgconn.PgError
	switch {
	case errors.As(err, &issue):
		fail(c, issue.code, issue.message)
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 404, "找不到对应的参数版本")
	case errors.As(err, &db) && (db.Code == "23505" || db.Code == "40001" || db.Code == "40P01"):
		fail(c, 409, "同类参数已有待审版本或数据已变化，请刷新")
	default:
		internal(c, err)
	}
}

func currentPolicy(ctx context.Context, tx pgx.Tx, domain string) (int64, policyConfig, error) {
	var cfg policyConfig
	var v int64
	err := tx.QueryRow(ctx, `SELECT version,config FROM manager_policy_versions WHERE domain=$1 AND effect IN ('active','offline')`, domain).Scan(&v, &cfg)
	if errors.Is(err, pgx.ErrNoRows) {
		return 0, policyDefault(domain), nil
	}
	if err == nil {
		err = cfg.validate(domain)
	}
	return v, cfg, err
}
func policyOne(ctx context.Context, tx pgx.Tx, id int64) (policyVersion, error) {
	rows, err := tx.Query(ctx, policySelect+" WHERE id=$1", id)
	if err != nil {
		return policyVersion{}, err
	}
	return pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[policyVersion])
}
func (s policyService) list(c *gin.Context) {
	domain := c.DefaultQuery("domain", "management")
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	id, err := strconv.ParseInt(c.DefaultQuery("id", "0"), 10, 64)
	if err != nil || id < 0 || policyFields[domain] == nil {
		fail(c, 400, "请核对参数类别及版本编号")
		return
	}
	ctx := c.Request.Context()
	var out gin.H
	err = pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{AccessMode: pgx.ReadOnly, IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		head, cfg, err := currentPolicy(ctx, tx, domain)
		if err != nil {
			return err
		}
		var pending bool
		var count int
		if err = tx.QueryRow(ctx, `SELECT count(*) FILTER (WHERE $2::bigint=0 OR id=$2),count(*) FILTER (WHERE state='pending')>0 FROM manager_policy_versions WHERE domain=$1`, domain, id).Scan(&count, &pending); err != nil {
			return err
		}
		rows, err := tx.Query(ctx, policySelect+` WHERE domain=$1 AND ($2::bigint=0 OR id=$2) ORDER BY version DESC LIMIT $3 OFFSET $4`, domain, id, size, offset)
		if err != nil {
			return err
		}
		items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[policyVersion])
		if err != nil {
			return err
		}
		for i := range items {
			items[i].Reason = auditText(items[i].Reason)
			items[i].DecisionReason = auditText(items[i].DecisionReason)
		}
		out = gin.H{"domain": domain, "version": head, "current": cfg, "defaults": policyDefault(domain), "fields": policyFields[domain], "items": items, "total": count, "pending": pending}
		return nil
	})
	if err != nil {
		policyFail(c, err)
		return
	}
	c.JSON(200, out)
}

func lockPolicy(ctx context.Context, tx pgx.Tx, domain string) error {
	_, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(hashtextextended($1,872))", domain)
	return err
}
func (s policyService) submit(c *gin.Context) {
	var in struct {
		Domain   string       `json:"domain"`
		Previous *int64       `json:"previous"`
		Action   string       `json:"action"`
		Source   *int64       `json:"source"`
		Config   policyConfig `json:"config"`
		Reason   string       `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	if policyFields[in.Domain] == nil || in.Previous == nil || *in.Previous < 0 || !validText(in.Reason, 200) || auditText(in.Reason) != in.Reason ||
		!(in.Action == "publish" && in.Source == nil && in.Config != nil || in.Action == "rollback" && in.Source != nil && in.Config == nil && *in.Source >= 0 && *in.Source < *in.Previous) {
		fail(c, 400, "请核对类别、操作、基准版本及原因，勿填写凭据")
		return
	}
	ctx, user := c.Request.Context(), actor(c).Username
	var id string
	var version int64
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		if err := lockPolicy(ctx, tx, in.Domain); err != nil {
			return err
		}
		current, before, err := currentPolicy(ctx, tx, in.Domain)
		if err != nil {
			return err
		}
		if current != *in.Previous {
			return policyIssue{409, "当前基准已变更，请重新核对"}
		}
		var source int64
		if in.Source != nil {
			source = *in.Source
			if source == 0 {
				if in.Domain != "management" {
					return policyIssue{400, "离线版本只能回退到已审批的历史版本"}
				}
				in.Config = policyDefault(in.Domain)
			} else {
				if err := tx.QueryRow(ctx, `SELECT config FROM manager_policy_versions WHERE domain=$1 AND version=$2 AND effect='archived'`, in.Domain, source).Scan(&in.Config); err != nil {
					return err
				}
			}
		}
		if err := in.Config.check(ctx, tx, in.Domain); err != nil {
			return err
		}
		if (current > 0 || in.Domain == "management") && maps.Equal(in.Config, before) {
			return policyIssue{400, "新版本没有变化"}
		}
		err = tx.QueryRow(ctx, `INSERT INTO manager_policy_versions(domain,version,previous,source,action,config,before_config,proposer,reason)
    VALUES($1,(SELECT coalesce(max(version),0)+1 FROM manager_policy_versions WHERE domain=$1),$2,$3,$4,$5,$6,$7,$8)
    RETURNING id::text,version`, in.Domain, current, source, in.Action, in.Config, before, user, in.Reason).Scan(&id, &version)
		if err != nil {
			return err
		}
		return audit(ctx, tx, user, "申请参数版本", in.Domain+"/"+id, in.Reason, before, gin.H{"action": in.Action, "version": version, "source": source, "config": in.Config, "state": "pending"})
	})
	if err != nil {
		policyFail(c, err)
		return
	}
	c.JSON(200, gin.H{"id": id, "version": version, "state": "pending"})
}

// Recheck full scope and both grants under the same transaction that applies a
// management policy. Rejections may safely retire an orphaned application.
func policyGrant(ctx context.Context, tx pgx.Tx, user, permission string) error {
	if user == "admin" {
		return nil
	}
	var active bool
	err := tx.QueryRow(ctx, `SELECT u.enabled AND NOT u.locked AND NOT u.must_change AND g.all_accounts AND r.permissions @> ARRAY['monitor.read',$2::text]
  FROM manager_users u JOIN manager_user_groups g ON g.name=u.group_name JOIN manager_roles r ON r.name=g.role_name
  WHERE u.username=$1 FOR SHARE OF u,g,r`, user, permission).Scan(&active)
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		return err
	}
	if !active {
		return policyIssue{403, "操作员已失去参数授权或全部账户范围"}
	}
	return nil
}
func (s policyService) review(c *gin.Context) {
	var in struct {
		Domain   string `json:"domain"`
		Version  int64  `json:"version"`
		Decision string `json:"decision"`
		Reason   string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	if err != nil || id <= 0 || policyFields[in.Domain] == nil || in.Version <= 0 || !validText(in.Reason, 200) || auditText(in.Reason) != in.Reason || in.Decision != "approved" && in.Decision != "rejected" {
		fail(c, 400, "请核对复核版本、决定和意见，勿填写凭据")
		return
	}
	ctx, user := c.Request.Context(), actor(c).Username
	effect := "rejected"
	err = pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		if err := lockPolicy(ctx, tx, in.Domain); err != nil {
			return err
		}
		item, err := policyOne(ctx, tx, id)
		if err != nil {
			return err
		}
		if item.State != "pending" || in.Domain != item.Domain || item.Version != in.Version {
			return policyIssue{409, "此版本与申请不匹配或已处理"}
		}
		if item.Proposer == user {
			return policyIssue{403, "申请人不能复核本人提交的版本"}
		}
		if err := policyGrant(ctx, tx, user, "review"); err != nil {
			return err
		}
		if in.Decision == "approved" {
			if err := policyGrant(ctx, tx, item.Proposer, "system.write"); err != nil {
				return err
			}
			head, base, err := currentPolicy(ctx, tx, item.Domain)
			if err != nil {
				return err
			}
			if head != item.Previous || !maps.Equal(base, item.Before) {
				return policyIssue{409, "版本基准已变化，请驳回后重新申请"}
			}
			if err := item.Config.check(ctx, tx, item.Domain); err != nil {
				return err
			}
			if _, err = tx.Exec(ctx, `UPDATE manager_policy_versions SET effect='archived' WHERE domain=$1 AND effect IN ('active','offline')`, item.Domain); err != nil {
				return err
			}
			effect = "offline"
			if item.Domain == "management" {
				effect = "active"
			}
		}
		if _, err = tx.Exec(ctx, `UPDATE manager_policy_versions SET state=$2,effect=$3,reviewer=$4,reviewed_at=clock_timestamp(),decision_reason=$5 WHERE id=$1`, id, in.Decision, effect, user, in.Reason); err != nil {
			return err
		}
		return audit(ctx, tx, user, "复核参数版本", item.Domain+"/"+item.ID, in.Reason, item.Before, gin.H{"action": item.Action, "config": item.Config, "version": item.Version, "effect": effect, "proposer": item.Proposer, "reviewer": user})
	})
	if err != nil {
		policyFail(c, err)
		return
	}
	c.JSON(200, gin.H{"state": in.Decision, "effect": effect})
}

func (s policyService) export(c *gin.Context) {
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	if err != nil || id < 1 {
		fail(c, 400, "无效版本编号")
		return
	}
	ctx := c.Request.Context()
	var out gin.H
	var filename string
	err = pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		item, err := policyOne(ctx, tx, id)
		if err != nil {
			return err
		}
		if item.State != "approved" {
			return policyIssue{409, "仅可导出已审批版本"}
		}
		if err := item.Config.validate(item.Domain); err != nil {
			return err
		}
		out = gin.H{"schema": 1, "offlineOnly": true, "tradeReceipt": nil, "domain": item.Domain, "version": item.Version, "config": item.Config, "effect": item.Effect, "reviewedAt": item.ReviewedAt}
		filename = "offline-" + item.Domain + "-v" + strconv.FormatInt(item.Version, 10) + ".json"
		return audit(ctx, tx, actor(c).Username, "导出离线参数", item.Domain+"/"+item.ID, "已复核版本", nil, out)
	})
	if err != nil {
		policyFail(c, err)
		return
	}
	c.Header("Content-Disposition", `attachment; filename="`+filename+`"`)
	c.JSON(200, out)
}
