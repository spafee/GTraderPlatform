package main

import (
	"context"
	"errors"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type accountTemplate struct {
	Name       string `json:"name"`
	Purpose    string `json:"purpose"`
	Level      string `json:"level"`
	Type       string `json:"type"`
	Status     string `json:"status"`
	MarginRate string `json:"marginRate"`
	OpenRate   string `json:"openRate"`
	CloseRate  string `json:"closeRate"`
	TodayRate  string `json:"todayRate"`
	Version    int64  `json:"version"`
}

type accountGroup struct {
	Name    string `json:"name"`
	Kind    string `json:"kind"`
	Parent  string `json:"parent"`
	Version int64  `json:"version"`
}

const accountTemplateFields = `name,level,purpose,account_type,status,margin_rate::text,open_rate::text,close_rate::text,today_rate::text,version`
const accountGroupFields = `name,kind,coalesce(parent,''),version`

func (a accounts) directory(c *gin.Context) {
	p := actor(c)
	ctx := c.Request.Context()
	var groups []accountGroup
	var templates []accountTemplate
	err := pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{AccessMode: pgx.ReadOnly, IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		rows, err := tx.Query(ctx, "SELECT "+accountGroupFields+" FROM manager_account_groups WHERE $1::boolean OR name=ANY($2::text[]) ORDER BY name", p.AllAccounts, p.Groups)
		if err != nil {
			return err
		}
		groups, err = pgx.CollectRows(rows, pgx.RowToStructByPos[accountGroup])
		if err != nil {
			return err
		}
		for i, g := range groups {
			if !p.managesGroup(g.Parent) {
				groups[i].Parent = ""
			}
		}
		rows, err = tx.Query(ctx, "SELECT "+accountTemplateFields+" FROM manager_account_templates ORDER BY name")
		if err != nil {
			return err
		}
		templates, err = pgx.CollectRows(rows, pgx.RowToStructByPos[accountTemplate])
		return err
	})
	accountResult(c, err, gin.H{"groups": groups, "templates": templates, "canManage": p.AllAccounts && p.Can("accounts.write")})
}

func directoryInput(c *gin.Context, name string, version int64, reason string) bool {
	return validGroup(name) && version >= 0 && (version == 0) == (c.Request.Method == "POST") && validText(strings.TrimSpace(reason), 200)
}

func (a accounts) saveGroup(c *gin.Context) {
	var req struct {
		accountGroup
		Reason string `json:"reason"`
	}
	if !readBody(c, &req) {
		return
	}
	if !directoryInput(c, req.Name, req.Version, req.Reason) || req.Name == req.Parent ||
		(req.Parent != "" && !validGroup(req.Parent)) ||
		(req.Kind != "机构" && req.Kind != "部门" && req.Kind != "交易团队" && req.Kind != "自定义") {
		fail(c, 400, "请核对分组名称、类别、上级分组、版本和原因")
		return
	}
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		// Serialize changes to the organization tree. Two independent edits
		// each passing a cycle check must not create a cycle together.
		if _, err := tx.Exec(ctx, "LOCK TABLE manager_account_groups IN SHARE ROW EXCLUSIVE MODE"); err != nil {
			return err
		}
		var before *accountGroup
		saved := req.accountGroup
		action := "新增账户组"
		if req.Version > 0 {
			var current accountGroup
			err := tx.QueryRow(ctx, "SELECT "+accountGroupFields+" FROM manager_account_groups WHERE name=$1", req.Name).
				Scan(&current.Name, &current.Kind, &current.Parent, &current.Version)
			if errors.Is(err, pgx.ErrNoRows) || err == nil && current.Version != req.Version {
				return errVersion
			}
			if err != nil {
				return err
			}
			before = &current
			action = "修改账户组"
			var cycle bool
			err = tx.QueryRow(ctx, `WITH RECURSIVE ancestors AS (
                SELECT name,parent FROM manager_account_groups WHERE name=$1
                UNION SELECT g.name,g.parent FROM ancestors a JOIN manager_account_groups g ON g.name=a.parent)
                SELECT EXISTS(SELECT FROM ancestors WHERE name=$2)`, req.Parent, req.Name).Scan(&cycle)
			if err != nil {
				return err
			}
			if cycle {
				return accountError("账户组不能以其下级作为上级")
			}
		}
		stmt := "INSERT INTO manager_account_groups(name,kind,parent) VALUES($1,$2,nullif($3,''))"
		if before != nil {
			stmt = "UPDATE manager_account_groups SET kind=$2,parent=nullif($3,''),version=version+1 WHERE name=$1"
		}
		if err := tx.QueryRow(ctx, stmt+" RETURNING version", req.Name, req.Kind, req.Parent).Scan(&saved.Version); err != nil {
			return err
		}
		return audit(ctx, tx, actor(c).Username, action, req.Name, strings.TrimSpace(req.Reason), before, saved)
	})
	accountResult(c, err, gin.H{"ok": true})
}

func scanTemplate(row pgx.Row) (accountTemplate, error) {
	var t accountTemplate
	err := row.Scan(&t.Name, &t.Level, &t.Purpose, &t.Type, &t.Status, &t.MarginRate, &t.OpenRate, &t.CloseRate, &t.TodayRate, &t.Version)
	return t, err
}

func loadTemplate(ctx context.Context, tx pgx.Tx, name string, version int64, lock string) (accountTemplate, error) {
	t, err := scanTemplate(tx.QueryRow(ctx, "SELECT "+accountTemplateFields+" FROM manager_account_templates WHERE name=$1 "+lock, name))
	if errors.Is(err, pgx.ErrNoRows) || err == nil && t.Version != version {
		return accountTemplate{}, errVersion
	}
	return t, err
}

func (a accounts) saveTemplate(c *gin.Context) {
	var req struct {
		accountTemplate
		Reason string `json:"reason"`
	}
	if !readBody(c, &req) {
		return
	}
	keepPurpose := req.Version > 0 && req.Purpose == "" && validAccountLevel(req.Level)
	if req.Level != "" {
		req.Level, req.Purpose = openingClassification(req.Level, req.Purpose)
	}
	if !directoryInput(c, req.Name, req.Version, req.Reason) || !validAccountPurpose(req.Purpose) || !validAccountLevel(req.Level) || !validAccountType(req.Type) ||
		!openStatus(req.Status) || !validDraftRates(req.MarginRate, req.OpenRate, req.CloseRate, req.TodayRate) {
		fail(c, 400, "请核对账户模板、费率草稿、版本和原因")
		return
	}
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		var before *accountTemplate
		action := "新增账户模板"
		stmt := `INSERT INTO manager_account_templates(name,level,account_type,status,margin_rate,open_rate,close_rate,today_rate,purpose)
            VALUES($1,$2,$3,$4,$5::text::numeric,$6::text::numeric,$7::text::numeric,$8::text::numeric,$9)`
		if req.Version > 0 {
			current, err := loadTemplate(ctx, tx, req.Name, req.Version, "FOR UPDATE")
			if err != nil {
				return err
			}
			before = &current
			if keepPurpose {
				req.Purpose = current.Purpose
			}
			action = "修改账户模板"
			stmt = `UPDATE manager_account_templates SET level=$2,account_type=$3,status=$4,margin_rate=$5::text::numeric,
                open_rate=$6::text::numeric,close_rate=$7::text::numeric,today_rate=$8::text::numeric,purpose=$9,version=version+1 WHERE name=$1`
		}
		saved, err := scanTemplate(tx.QueryRow(ctx, stmt+" RETURNING "+accountTemplateFields,
			req.Name, req.Level, req.Type, req.Status, req.MarginRate, req.OpenRate, req.CloseRate, req.TodayRate, req.Purpose))
		if err != nil {
			return err
		}
		return audit(ctx, tx, actor(c).Username, action, req.Name, strings.TrimSpace(req.Reason), before, saved)
	})
	accountResult(c, err, gin.H{"ok": true})
}
