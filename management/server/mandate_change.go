package main

import (
	"slices"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

func registerMandates(r *gin.RouterGroup, a accounts) {
	g := r.Group("/mandates", require("accounts.read"), require("mandates.read"))
	g.GET("", a.listMandates)
	g.GET("/templates", a.mandateTemplates)
	g.POST("/templates", require("mandates.write"), entireScope, a.saveMandateTemplate)
	g.POST("", require("mandates.write"), a.proposeMandates)
	g.POST("/:id/review", require("review"), a.reviewMandate)
	g.POST("/check", a.checkMandate)
	g.GET("/devices", entireScope, a.devices)
	g.POST("/devices", entireScope, a.changeDevices)
	g.GET("/trader-accounts", requireAdmin, entireScope, a.traderAccounts)
	g.POST("/preopen", requireAdmin, entireScope, require("reference.read"), require("rates.read"), require("funds.read"), require("settlement.read"), require("trades.read"), require("risk.read"), a.preopen)
	g.POST("/family", requireAdmin, entireScope, require("rates.read"), require("funds.read"), a.familyAdmission)
}
func (a accounts) mandateTemplates(c *gin.Context) {
	rows, err := a.db.Query(c.Request.Context(), "SELECT name,version,policy FROM manager_mandate_templates ORDER BY name")
	if err != nil {
		internal(c, err)
		return
	}
	list, err := pgx.CollectRows(rows, pgx.RowToStructByPos[mandateTemplate])
	if err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{"items": list})
}

func (a accounts) saveMandateTemplate(c *gin.Context) {
	var req struct {
		mandateTemplate
		Reason string `json:"reason"`
	}
	if !readBody(c, &req) {
		return
	}
	req.Reason = strings.TrimSpace(req.Reason)
	if !validText(req.Name, 40) || strings.TrimSpace(req.Name) != req.Name || req.Version < 0 || !validText(req.Reason, 200) {
		fail(c, 400, "请核对模板名称、版本与原因")
		return
	}
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		if err := req.Policy.validate(ctx, tx); err != nil {
			return err
		}
		var before *mandateTemplate
		if req.Version == 0 {
			if _, err := tx.Exec(ctx, "INSERT INTO manager_mandate_templates(name,policy) VALUES($1,$2)", req.Name, req.Policy); err != nil {
				return err
			}
		} else {
			before = &mandateTemplate{Name: req.Name, Version: req.Version}
			if err := tx.QueryRow(ctx, "SELECT policy FROM manager_mandate_templates WHERE name=$1 AND version=$2 FOR UPDATE", req.Name, req.Version).Scan(&before.Policy); err != nil {
				if err == pgx.ErrNoRows {
					return errMandateChanged
				}
				return err
			}
			if _, err := tx.Exec(ctx, "UPDATE manager_mandate_templates SET policy=$1,version=version+1 WHERE name=$2", req.Policy, req.Name); err != nil {
				return err
			}
		}
		req.Version++
		return audit(ctx, tx, actor(c).Username, "保存交易权限模板", req.Name, req.Reason, before, req.mandateTemplate)
	})
	if err != nil {
		mandateFailure(c, err)
		return
	}
	c.JSON(200, req.mandateTemplate)
}

type mandateApplication struct {
	Revokes         string         `json:"revokes"`
	Accounts        []string       `json:"accounts"`
	From            string         `json:"from"`
	Until           string         `json:"until"`
	Template        string         `json:"template"`
	TemplateVersion int64          `json:"templateVersion"`
	Policy          *mandatePolicy `json:"policy"`
	Reason          string         `json:"reason"`
}

func (a accounts) proposeMandates(c *gin.Context) {
	var req mandateApplication
	if !readBody(c, &req) {
		return
	}
	req.Reason = strings.TrimSpace(req.Reason)
	if req.Revokes != "" {
		n, e := strconv.ParseInt(req.Revokes, 10, 64)
		if e != nil || n <= 0 || strconv.FormatInt(n, 10) != req.Revokes || len(req.Accounts) != 1 || req.Policy != nil || req.Template != "" || req.Until != "" || req.From < tradeDay {
			fail(c, 400, "撤销须指定单户、原授权和非历史交易日")
			return
		}
		req.Policy = &mandatePolicy{Markets: []string{}, Products: []string{}, Contracts: []string{}, Rights: []string{}}
	}
	if !validText(req.Reason, 200) || !opsDate(req.From) || req.Until != "" && (!opsDate(req.Until) || req.Until < req.From) ||
		len(req.Accounts) < 1 || len(req.Accounts) > 100 || !uniqueValid(req.Accounts, idPattern.MatchString) ||
		req.Template == "" && (req.TemplateVersion != 0 || req.Policy == nil) || req.Template != "" && (req.TemplateVersion < 1 || req.Policy != nil || !validText(req.Template, 40)) {
		fail(c, 400, "请核对授权对象、有效期、模板和原因。每批最多 100 户。")
		return
	}
	ctx, p := c.Request.Context(), actor(c)
	slices.Sort(req.Accounts)
	ids := []string{}
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		if req.Template != "" {
			req.Policy = &mandatePolicy{}
			err := tx.QueryRow(ctx, "SELECT policy FROM manager_mandate_templates WHERE name=$1 AND version=$2 FOR SHARE", req.Template, req.TemplateVersion).Scan(req.Policy)
			if err == pgx.ErrNoRows {
				return errMandateChanged
			}
			if err != nil {
				return err
			}
		}
		if err := req.Policy.validate(ctx, tx); err != nil {
			return err
		}
		for _, account := range req.Accounts {
			status, rev, err := mandateAccount(ctx, tx, p, account, true)
			if err != nil {
				return err
			}
			if err := checkScopeChange(ctx, tx, p, account, req.From, req.Policy.ChildScope, req.Revokes); err != nil {
				return err
			}
			if status == "已销户" {
				return mandateError("已销户账户不可授权")
			}
			if req.Revokes != "" {
				original, e := currentMandate(ctx, tx, account, req.From)
				if e != nil {
					return e
				}
				if original == nil || original.ID != req.Revokes {
					return errMandateChanged
				}
			}
			rows, err := tx.Query(ctx, `INSERT INTO manager_mandates(account,account_version,starts,ends,template,template_version,policy,applicant,reason,revokes)
     VALUES($1,$2,$3::date,nullif($4,'')::date,$5,$6,$7,$8,$9,nullif($10::text,'')::bigint) RETURNING `+mandateColumns, account, rev, req.From, req.Until, req.Template, req.TemplateVersion, req.Policy, p.Username, req.Reason, req.Revokes)
			if err != nil {
				return err
			}
			saved, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[mandateEntry])
			if err != nil {
				return err
			}
			ids = append(ids, saved.ID)
			if err = audit(ctx, tx, p.Username, "申请交易权限", account, req.Reason, nil, saved); err != nil {
				return err
			}
		}
		return nil
	})
	if err != nil {
		mandateFailure(c, err)
		return
	}
	c.JSON(200, gin.H{"ids": ids})
}

func (a accounts) reviewMandate(c *gin.Context) {
	var req struct {
		Approve *bool  `json:"approve"`
		Reason  string `json:"reason"`
	}
	if !readBody(c, &req) {
		return
	}
	req.Reason = strings.TrimSpace(req.Reason)
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	if err != nil || id <= 0 || req.Approve == nil || !validText(req.Reason, 200) {
		fail(c, 400, "请核对申请编号及复核意见")
		return
	}
	ctx, p := c.Request.Context(), actor(c)
	var saved mandateEntry
	err = pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		rows, err := tx.Query(ctx, "SELECT "+mandateColumns+` FROM manager_mandates WHERE account IN
    (SELECT id FROM manager_accounts WHERE `+accountScopeSQL+`) AND id=$4 FOR UPDATE`, append(p.scopeArgs(), id)...)
		if err != nil {
			return err
		}
		before, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[mandateEntry])
		if err != nil {
			return err
		}
		if before.State != "pending" {
			return errMandateChanged
		}
		if before.Applicant == p.Username {
			return errScope
		}
		status, rev, err := mandateAccount(ctx, tx, p, before.Account, true)
		if err != nil {
			return err
		}
		action, state := "驳回交易权限", "rejected"
		if *req.Approve {
			if status == "已销户" || rev != before.Revision {
				return errMandateChanged
			}
			if err := checkScopeChange(ctx, tx, p, before.Account, before.From, before.Policy.ChildScope, before.Revokes); err != nil {
				return err
			}
			if err := before.Policy.validate(ctx, tx); err != nil {
				return err
			}
			action, state = "批准交易权限", "approved"
			if before.Revokes != "" {
				original, e := currentMandate(ctx, tx, before.Account, before.From)
				if e != nil {
					return e
				}
				if original == nil || original.ID != before.Revokes || len(before.Policy.Rights) != 0 || len(before.Policy.Markets) != 0 {
					return errMandateChanged
				}
				action = "批准撤销交易权限"
			}
		}
		rows, err = tx.Query(ctx, "UPDATE manager_mandates SET state=$1,command=CASE WHEN $1='approved' THEN gen_random_uuid() END,reviewer=$2,review_note=$3,reviewed_at=now() WHERE id=$4 RETURNING "+mandateColumns, state, p.Username, req.Reason, id)
		if err != nil {
			return err
		}
		saved, err = pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[mandateEntry])
		if err != nil {
			return err
		}
		return audit(ctx, tx, p.Username, action, before.Account, req.Reason, before, saved)
	})
	if err != nil {
		mandateFailure(c, err)
		return
	}
	c.JSON(200, saved)
}
