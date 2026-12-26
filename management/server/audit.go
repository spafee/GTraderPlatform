package main

import (
	"context"
	"encoding/json"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

func audit(ctx context.Context, tx pgx.Tx, username, action, target, reason string, before, after any) error {
	_, err := tx.Exec(ctx, `INSERT INTO manager_audit(username,action,target,reason,before_value,after_value)
        VALUES($1,$2,$3,$4,$5,$6)`, username, action, target, reason, before, after)
	return err
}

func record(ctx context.Context, db *pgxpool.Pool, username, action, target, reason string, after any) error {
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error { return audit(ctx, tx, username, action, target, reason, nil, after) })
}

type auditEntry struct {
	ID       int64           `json:"id"`
	At       time.Time       `json:"at"`
	Username string          `json:"username"`
	Action   string          `json:"action"`
	Target   string          `json:"target"`
	Reason   string          `json:"reason"`
	Before   json.RawMessage `json:"before"`
	After    json.RawMessage `json:"after"`
}

func (a accounts) history(c *gin.Context) {
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	q := c.Query("q")
	if q != "" && !validText(q, 80) {
		fail(c, 400, "查询条件无效")
		return
	}
	ctx := c.Request.Context()
	const from = ` FROM manager_audit
        WHERE $1::text='' OR strpos(lower(username||' '||action||' '||target||' '||reason),lower($1))>0`
	var items []auditEntry
	var total int
	opts := pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}
	err := pgx.BeginTxFunc(ctx, a.db, opts, func(tx pgx.Tx) error {
		if err := tx.QueryRow(ctx, "SELECT count(*)"+from, q).Scan(&total); err != nil {
			return err
		}
		rows, err := tx.Query(ctx, `SELECT id,at,username,action,target,reason,before_value,after_value`+from+" ORDER BY id DESC LIMIT $2 OFFSET $3", q, size, offset)
		if err != nil {
			return err
		}
		items, err = pgx.CollectRows(rows, pgx.RowToStructByPos[auditEntry])
		return err
	})
	if err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{"items": items, "total": total})
}
