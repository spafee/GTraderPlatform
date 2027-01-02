package main

import (
	"context"
	_ "embed"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed monitor.sql
var monitorSchema string

type monitorService struct{ db *pgxpool.Pool }

func registerMonitor(g *gin.RouterGroup, db *pgxpool.Pool) {
	api := g.Group("/monitor", entireScope, require("monitor.read"))
	svc := monitorService{db}
	api.GET("", svc.overview)
	api.GET("/accounts", require("accounts.read"), svc.accounts)
}

type monitorIncident struct {
	ID       string     `json:"id"`
	Code     string     `json:"code"`
	Severity string     `json:"severity"`
	Summary  string     `json:"summary"`
	Version  int64      `json:"version"`
	OpenedAt time.Time  `json:"openedAt"`
	ClosedAt *time.Time `json:"closedAt"`
}

func (s monitorService) overview(c *gin.Context) {
	n, offset, ok := pageParams(c)
	if !ok {
		return
	}
	current := c.Query("status")
	if current != "" && current != "open" && current != "closed" {
		fail(c, 400, "请核对告警状态")
		return
	}
	ctx := c.Request.Context()
	var out gin.H
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		m, err := readMonitor(ctx, tx)
		if err != nil {
			return err
		}
		if err = m.business(ctx, tx, actor(c)); err != nil {
			return err
		}
		const filter = ` FROM manager_monitor_alerts WHERE ($1::text='' OR (closed_at IS NULL)=($1='open'))`
		var total int
		if err = tx.QueryRow(ctx, "SELECT count(*)"+filter, current).Scan(&total); err != nil {
			return err
		}
		rows, err := tx.Query(ctx, `SELECT id::text,code,severity,summary,version,opened_at,closed_at`+filter+" ORDER BY manager_monitor_alerts.id DESC LIMIT $2 OFFSET $3", current, n, offset)
		if err != nil {
			return err
		}
		items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[monitorIncident])
		if err != nil {
			return err
		}
		out = gin.H{"snapshot": m, "total": total, "items": items}
		return nil
	})
	if err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, out)
}

type monitorAccount struct {
	ID        string `json:"id"`
	Terminals int    `json:"terminals"`
	Online    int    `json:"online"`
	Counters  int    `json:"counters"`
}

func (s monitorService) accounts(c *gin.Context) {
	n, offset, ok := pageParams(c)
	if !ok {
		return
	}
	query := strings.TrimSpace(c.Query("q"))
	if query != "" && !validText(query, 32) {
		fail(c, 400, "请核对账户查询关键字")
		return
	}
	ctx := c.Request.Context()
	var items []monitorAccount
	var total int
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		const filter = ` FROM manager_accounts WHERE $1::text='' OR starts_with(id,$1)`
		if err := tx.QueryRow(ctx, "SELECT count(*)"+filter, query).Scan(&total); err != nil {
			return err
		}
		rows, err := tx.Query(ctx, `WITH selected AS (SELECT id`+filter+` ORDER BY id LIMIT $2 OFFSET $3)
   SELECT s.id,t.terminals,t.online,(SELECT count(*) FROM manager_account_counters b WHERE b.account_id=s.id)
   FROM selected s CROSS JOIN LATERAL (SELECT count(*) terminals,count(*) FILTER (WHERE online) online
    FROM manager_account_terminals WHERE account_id=s.id) t ORDER BY s.id`, query, n, offset)
		if err != nil {
			return err
		}
		items, err = pgx.CollectRows(rows, pgx.RowToStructByPos[monitorAccount])
		return err
	})
	if err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{"total": total, "items": items})
}

// At most one collector per database. A changed observation closes the old
// episode and starts a new one atomically. Read requests perform no sampling
// writes. Retention never touches open alerts, audit entries or ledgers.
func runMonitor(ctx context.Context, db *pgxpool.Pool) error {
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		var locked bool
		if err := tx.QueryRow(ctx, "SELECT pg_try_advisory_xact_lock(197713,7)").Scan(&locked); err != nil || !locked {
			return err
		}
		if err := lockPolicy(ctx, tx, "management"); err != nil {
			return err
		}
		m, err := readMonitor(ctx, tx)
		if err != nil {
			return err
		}
		if _, err = tx.Exec(ctx, `INSERT INTO manager_monitor_samples(at,heap_bytes,version) VALUES($1,$2,$3)`, m.At, m.Heap, m.Version); err != nil {
			return err
		}
		codes := make([]string, 0, len(m.Alerts))
		for _, alert := range m.Alerts {
			codes = append(codes, alert.Code)
			if _, err = tx.Exec(ctx, `UPDATE manager_monitor_alerts SET closed_at=$1
    WHERE closed_at IS NULL AND code=$2 AND (severity<>$3 OR summary<>$4)`, m.At, alert.Code, alert.Severity, alert.Summary); err != nil {
				return err
			}
			if _, err = tx.Exec(ctx, `INSERT INTO manager_monitor_alerts(code,severity,summary,version,opened_at)
    VALUES($1,$2,$3,$4,$5) ON CONFLICT DO NOTHING`, alert.Code, alert.Severity, alert.Summary, m.Version, m.At); err != nil {
				return err
			}
		}
		if _, err = tx.Exec(ctx, `UPDATE manager_monitor_alerts SET closed_at=$1 WHERE closed_at IS NULL AND NOT(code=ANY($2::text[]))`, m.At, codes); err != nil {
			return err
		}
		cutoff := m.At.Add(-time.Duration(m.Config.number("retainDays")) * 24 * time.Hour)
		if _, err = tx.Exec(ctx, `DELETE FROM manager_monitor_samples WHERE at<$1`, cutoff); err != nil {
			return err
		}
		_, err = tx.Exec(ctx, `DELETE FROM manager_monitor_alerts WHERE closed_at<$1`, cutoff)
		return err
	})
}
