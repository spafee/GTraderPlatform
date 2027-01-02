package main

import (
	"context"
	"errors"
	"slices"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type reportStamp struct {
	grants, revision string
	prepared         bool
}

// Workers and downloads resolve the current user in their own repeatable
// snapshot, without consulting a request cookie or loading a password hash.
// A group member leaving scope also invalidates already generated files.
func reportPrincipal(ctx context.Context, tx pgx.Tx, name string) (principal, string, error) {
	p := principal{Username: name, Role: "operator", Accounts: []string{}, Groups: []string{}}
	var userVersion, groupVersion, roleVersion int64
	var group, role, members string
	if name == "admin" || name == "viewer" {
		p.Role = name
		p.AllAccounts = true
		p.Permissions = viewerPermissions
		if name == "admin" {
			p.Permissions = accessPermissions
		}
	} else {
		err := tx.QueryRow(ctx, `SELECT u.version,g.name,g.version,r.name,r.version,r.permissions,g.all_accounts,g.account_groups,g.account_ids
     FROM manager_users u JOIN manager_user_groups g ON g.name=u.group_name
     JOIN manager_roles r ON r.name=g.role_name WHERE u.username=$1 AND u.enabled AND NOT u.locked AND NOT u.must_change`, name).
			Scan(&userVersion, &group, &groupVersion, &role, &roleVersion, &p.Permissions, &p.AllAccounts, &p.Groups, &p.Accounts)
		if errors.Is(err, pgx.ErrNoRows) {
			return p, "", errScope
		}
		if err != nil {
			return p, "", err
		}
	}
	if len(p.Groups) > 0 {
		if err := tx.QueryRow(ctx, `SELECT coalesce(string_agg(id,',' ORDER BY id),'') FROM manager_accounts WHERE `+accountScopeSQL, p.scopeArgs()...).Scan(&members); err != nil {
			return p, "", err
		}
	}
	digest, err := fundDigest(p, userVersion, group, groupVersion, role, roleVersion, members)
	return p, digest, err
}

func checkReportFilter(ctx context.Context, tx pgx.Tx, p principal, q reportQuery) error {
	if runReportSource(q.Kind) != "" {
		if !readsRun(p) || p.Role != "admin" {
			return errScope
		}
		return nil
	}
	account, group := q.Filters["account"], q.Filters["group"]
	if account == "" && group == "" {
		return nil
	}
	var ok bool
	if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_accounts WHERE `+accountScopeSQL+`
    AND ($4::text='' OR id=$4) AND ($5::text='' OR group_name=$5))`, append(p.scopeArgs(), account, group)...).Scan(&ok); err != nil {
		return err
	}
	if !ok {
		return errScope
	}
	return nil
}

func reportSnapshot(ctx context.Context, tx pgx.Tx, actor principal, k reportKind, q reportQuery) (reportStamp, error) {
	var snap reportStamp
	p, grants, err := reportPrincipal(ctx, tx, actor.Username)
	if err != nil {
		return snap, err
	}
	if !k.allowed(p) || actor.AllAccounts != p.AllAccounts || !slices.Equal(actor.Accounts, p.Accounts) || !slices.Equal(actor.Groups, p.Groups) || !slices.Equal(actor.Permissions, p.Permissions) {
		return snap, errScope
	}
	if err := checkReportFilter(ctx, tx, p, q); err != nil {
		return snap, err
	}
	if runReportSource(k.Key) != "" {
		return runReportStamp(ctx, tx, k, grants)
	}
	var versions string
	err = tx.QueryRow(ctx, `SELECT string_agg(name||'='||version,',' ORDER BY name),bool_or(name='history' AND prepared=version)
 FROM manager_report_sources WHERE name='account' OR name=ANY($1::text[])`, k.domains).Scan(&versions, &snap.prepared)
	if err != nil {
		return snap, err
	}
	if snap.prepared && q.Kind == "monthly" && !q.Detail && q.wholeMonths() {
		if err := tx.QueryRow(ctx, `SELECT NOT EXISTS(SELECT FROM manager_fund_balances WHERE day BETWEEN $1 AND $2 AND currency='CNY')`, q.From, q.To).Scan(&snap.prepared); err != nil {
			return snap, err
		}
	}
	snap.grants = grants
	snap.revision, err = fundDigest(k.Key, grants, versions)
	return snap, err
}

type reportPlan struct {
	ID        string      `json:"id"`
	Name      string      `json:"name"`
	Query     reportQuery `json:"query"`
	CreatedAt time.Time   `json:"createdAt"`
}

func (s reportService) plans(c *gin.Context) {
	p, ctx := actor(c), c.Request.Context()
	items := []reportPlan{}
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		rows, err := tx.Query(ctx, "SELECT id::text,name,query,created_at FROM manager_report_plans WHERE owner_name=$1 ORDER BY manager_report_plans.id DESC", p.Username)
		if err != nil {
			return err
		}
		all, err := pgx.CollectRows(rows, pgx.RowToStructByPos[reportPlan])
		if err != nil {
			return err
		}
		for _, item := range all {
			if _, err := item.Query.validate(p); err != nil {
				continue
			}
			if err := checkReportFilter(ctx, tx, p, item.Query); err != nil {
				if errors.Is(err, errScope) {
					continue
				}
				return err
			}
			items = append(items, item)
		}
		return nil
	})
	if err != nil {
		reportFail(c, err)
		return
	}
	c.JSON(200, gin.H{"items": items})
}

func (s reportService) save(c *gin.Context) {
	var input struct {
		Name  string      `json:"name"`
		Query reportQuery `json:"query"`
	}
	if !readBody(c, &input) {
		return
	}
	name := strings.TrimSpace(input.Name)
	if !validText(name, 40) {
		fail(c, 400, "方案名称应为 1 至 40 字")
		return
	}
	p, ctx := actor(c), c.Request.Context()
	if _, err := input.Query.validate(p); err != nil {
		reportFail(c, err)
		return
	}
	item := reportPlan{Name: name, Query: input.Query}
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(197714,hashtext($1))", p.Username); err != nil {
			return err
		}
		if err := checkReportFilter(ctx, tx, p, input.Query); err != nil {
			return err
		}
		var count int
		if err := tx.QueryRow(ctx, "SELECT count(*) FROM manager_report_plans WHERE owner_name=$1", p.Username).Scan(&count); err != nil {
			return err
		}
		if count >= 30 {
			return reportError("每人最多保存 30 个查询方案")
		}
		if err := tx.QueryRow(ctx, "INSERT INTO manager_report_plans(owner_name,name,query) VALUES($1,$2,$3) RETURNING id::text,created_at", p.Username, name, input.Query).Scan(&item.ID, &item.CreatedAt); err != nil {
			return err
		}
		return audit(ctx, tx, p.Username, "保存报表方案", item.ID, "保存个人查询条件", nil, item)
	})
	if err != nil {
		reportFail(c, err)
		return
	}
	c.JSON(200, item)
}
func (s reportService) remove(c *gin.Context) {
	p, ctx, id := actor(c), c.Request.Context(), c.Param("id")
	if !validFundID(id) {
		fail(c, 400, "方案编号无效")
		return
	}
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		var name string
		err := tx.QueryRow(ctx, "DELETE FROM manager_report_plans WHERE owner_name=$1 AND id=$2::text::bigint RETURNING name", p.Username, id).Scan(&name)
		if err != nil {
			return err
		}
		return audit(ctx, tx, p.Username, "删除报表方案", id, "删除个人查询条件", gin.H{"name": name}, nil)
	})
	if err != nil {
		reportFail(c, err)
		return
	}
	c.JSON(200, gin.H{"id": id})
}
