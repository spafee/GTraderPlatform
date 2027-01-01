package main

import (
	"context"
	_ "embed"
	"errors"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
)

//go:embed mandate.sql
var mandateSchema string

type mandateTemplate struct {
	Name    string        `json:"name"`
	Version int64         `json:"version"`
	Policy  mandatePolicy `json:"policy"`
}
type mandateEntry struct {
	Revokes         string        `json:"revokes,omitempty"`
	Command         string        `json:"command,omitempty"`
	Receipt         string        `json:"receipt,omitempty"`
	ID              string        `json:"id"`
	Account         string        `json:"account"`
	Revision        int64         `json:"revision"`
	From            string        `json:"from"`
	Until           string        `json:"until"`
	Template        string        `json:"template"`
	TemplateVersion int64         `json:"templateVersion"`
	Policy          mandatePolicy `json:"policy"`
	Applicant       string        `json:"applicant"`
	Reason          string        `json:"reason"`
	State           string        `json:"state"`
	SubmittedAt     time.Time     `json:"submittedAt"`
	Reviewer        string        `json:"reviewer"`
	ReviewNote      string        `json:"reviewNote"`
	ReviewedAt      *time.Time    `json:"reviewedAt"`
}

const mandateColumns = `coalesce(revokes::text,''),coalesce(command::text,''),
 coalesce((SELECT x.receipt::text FROM manager_offline_permissions x WHERE x.command=manager_mandates.command
 AND x.mandate=manager_mandates.id AND x.account=manager_mandates.account AND x.payload=to_jsonb(manager_mandates)),''),id::text,account,account_version,to_char(starts,'YYYY-MM-DD'),coalesce(to_char(ends,'YYYY-MM-DD'),''),
 template,template_version,policy,applicant,reason,state,submitted_at,reviewer,review_note,reviewed_at`

func mandateFailure(c *gin.Context, err error) {
	var invalid mandateError
	var pg *pgconn.PgError
	switch {
	case errors.Is(err, errScope):
		fail(c, 403, "无权处理此账户或复核本人申请")
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 404, "未找到已授权的账户、申请或模板")
	case errors.Is(err, errMandateChanged), errors.As(err, &pg) && (pg.Code == "23505" || pg.Code == "40001"):
		fail(c, 409, "存在待审申请或版本已变化，请刷新后核对")
	case errors.As(err, &invalid):
		fail(c, 400, invalid.Error())
	case errors.Is(err, errWallClock):
		fail(c, 409, err.Error())
	default:
		internal(c, err)
	}
}

// The latest effective grant supersedes older snapshots permanently, even
// if it subsequently expires. An expired grant must never reactivate one.
func currentMandate(ctx context.Context, tx pgx.Tx, account, day string) (*mandateEntry, error) {
	rows, err := tx.Query(ctx, "SELECT "+mandateColumns+` FROM manager_mandates
 WHERE account=$1 AND state='approved' AND starts<=$2::date
 AND NOT EXISTS(SELECT FROM manager_mandates block WHERE block.account=$1 AND block.state='approved' AND block.revokes IS NOT NULL AND block.starts<=$2::date AND block.id>manager_mandates.id)
 ORDER BY starts DESC,id DESC LIMIT 1`, account, day)
	if err != nil {
		return nil, err
	}
	m, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[mandateEntry])
	if errors.Is(err, pgx.ErrNoRows) || err == nil && m.Until != "" && m.Until < day {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	if m.Revokes != "" {
		return nil, nil
	}
	return &m, nil
}

// A profile edit leaves the prior interval behind. A later allocation
// starts at that newer version and cannot revive an earlier grant.
const grantFloorSQL = `CASE WHEN allocation_versions @> version THEN lower(allocation_versions) ELSE version END`

const tradingAccountsSQL = `(SELECT id,name,parent_id,status,purpose,version,` + grantFloorSQL + ` AS grant_floor FROM manager_accounts)`

type grantVersions struct{ floor, current int64 }

func (v grantVersions) accepts(g *mandateEntry) bool {
	return g != nil && g.Receipt != "" && v.floor > 0 && g.Revision >= v.floor && g.Revision <= v.current
}

func tradingVersions(ctx context.Context, tx pgx.Tx, p principal, id string) (string, grantVersions, error) {
	var status string
	var v grantVersions
	err := tx.QueryRow(ctx, "SELECT status,version,"+grantFloorSQL+" FROM manager_accounts WHERE "+accountScopeSQL+" AND id=$4", append(p.scopeArgs(), id)...).Scan(&status, &v.current, &v.floor)
	return status, v, err
}

func mandateAccount(ctx context.Context, tx pgx.Tx, p principal, id string, lock bool) (string, int64, error) {
	var status string
	var rev int64
	sql := "SELECT status,version FROM manager_accounts WHERE " + accountScopeSQL + " AND id=$4"
	if lock {
		sql += " FOR SHARE"
	}
	err := tx.QueryRow(ctx, sql, append(p.scopeArgs(), id)...).Scan(&status, &rev)
	return status, rev, err
}

func (a accounts) listMandates(c *gin.Context) {
	focus, ok := approvalFocus(c)
	if !ok {
		return
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	id, state, day := c.Query("account"), c.Query("state"), c.DefaultQuery("day", tradeDay)
	if id != "" && !idPattern.MatchString(id) || !opsDate(day) || state != "" && state != "pending" && state != "approved" && state != "rejected" {
		fail(c, 400, "请核对查询账户、日期或审批状态")
		return
	}
	ctx := c.Request.Context()
	p := actor(c)
	var current *mandateEntry
	var list []mandateEntry
	var status string
	err := pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var err error
		if id != "" {
			status, _, err = mandateAccount(ctx, tx, p, id, false)
			if err != nil {
				return err
			}
			current, err = currentMandate(ctx, tx, id, day)
			if err != nil {
				return err
			}
		}
		rows, err := tx.Query(ctx, "SELECT "+mandateColumns+` FROM manager_mandates
  WHERE account IN (SELECT id FROM manager_accounts WHERE `+accountScopeSQL+`)
  AND ($4::text='' OR account=$4) AND ($5::text='' OR state=$5) AND ($6::bigint=0 OR manager_mandates.id=$6)
  ORDER BY manager_mandates.id DESC LIMIT $7 OFFSET $8`, append(p.scopeArgs(), id, state, focus, size+1, offset)...)
		if err != nil {
			return err
		}
		list, err = pgx.CollectRows(rows, pgx.RowToStructByPos[mandateEntry])
		return err
	})
	if err != nil {
		mandateFailure(c, err)
		return
	}
	c.JSON(200, gin.H{"items": list[:min(size, len(list))], "more": len(list) > size, "current": current, "status": status})
}

func (a accounts) checkMandate(c *gin.Context) {
	var q mandateProbe
	if !readBody(c, &q) {
		return
	}
	if !q.validate() {
		fail(c, 400, "请核对账户、日期和试算条件")
		return
	}
	var reason string
	var grant *mandateEntry
	ctx := c.Request.Context()
	err := pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		status, _, err := mandateAccount(ctx, tx, actor(c), q.Account, false)
		if err != nil {
			return err
		}
		grant, err = currentMandate(ctx, tx, q.Account, q.Day)
		if err != nil {
			return err
		}
		reason, err = q.evaluate(ctx, tx, status, grant)
		return err
	})
	if err != nil {
		mandateFailure(c, err)
		return
	}
	c.JSON(200, gin.H{"allowed": reason == "", "reason": reason, "source": grant})
}
