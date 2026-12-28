package main

import (
	"bytes"
	"encoding/csv"
	"encoding/json"
	"errors"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

func (a accounts) evidence(c *gin.Context) {
	id, _, ok := runtimeSource()
	if !ok {
		fail(c, 503, "未绑定观测批次")
		return
	}
	ctx := c.Request.Context()
	day, account, kind := c.Query("day"), c.Query("account"), c.Query("kind")
	export := c.Query("export") == "1"
	if export && (!actor(c).Can("funds.export") || !actor(c).Can("accounts.export")) {
		fail(c, 403, "缺少账户或资金导出权限")
		return
	}
	if day != "" && !opsDate(day) || len(kind) > 32 {
		fail(c, 400, "筛选条件无效")
		return
	}
	if account != "" {
		n, e := strconv.ParseUint(account, 10, 64)
		if e != nil || n == 0 || account != strconv.FormatUint(n, 10) {
			fail(c, 400, "账户号无效")
			return
		}
	}
	// matchOrdersSQL assigns negative lines to observations with no sealed
	// counterpart. They follow the positive proof lines in the same snapshot.
	before, e := strconv.ParseInt(c.DefaultQuery("before", "9223372036854775807"), 10, 64)
	if e != nil || before == 0 {
		fail(c, 400, "游标无效")
		return
	}
	tx, err := a.db.BeginTx(ctx, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly})
	if err != nil {
		internal(c, err)
		return
	}
	defer tx.Rollback(ctx)
	var terms, confirmed int64
	var frozen bool
	var at time.Time
	var summary json.RawMessage
	err = tx.QueryRow(ctx, `SELECT segments,confirmed,frozen,captured_at,summary FROM manager_v2_checks WHERE run=$1`, id).Scan(&terms, &confirmed, &frozen, &at, &summary)
	if errors.Is(err, pgx.ErrNoRows) {
		fail(c, 409, "此批次尚无独立核账结果")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	pin := id + "-" + strconv.FormatInt(at.UnixMicro(), 10)
	if c.Query("cut") != pin && (export || c.Query("before") != "" || c.Query("cut") != "") {
		fail(c, 409, "核账批次变化，请重新查询")
		return
	}
	filter := ` FROM manager_v2_proofs WHERE run=$1 AND ($2='' OR day=NULLIF($2,'')::date) AND ($3='' OR account=$3) AND ($4='' OR kind=$4) AND (NOT $5 OR comparison NOT IN ('matched','independent'))`
	args := []any{id, day, account, kind, c.Query("differences") == "1"}
	var count, differences int64
	if err = tx.QueryRow(ctx, "SELECT count(*),count(*) FILTER (WHERE comparison NOT IN ('matched','independent'))"+filter, args...).Scan(&count, &differences); err != nil {
		internal(c, err)
		return
	}
	limit := 51
	if export {
		if count > 20000 {
			fail(c, 413, "超过两万条，请先缩小查询范围")
			return
		}
		limit = 20000
		before = 1<<63 - 1
	}
	rows, err := tx.Query(ctx, `SELECT body||jsonb_build_object('sequence',line::text,'comparison',comparison)`+filter+" AND line<$6 ORDER BY line DESC LIMIT $7", append(args, before, limit)...)
	if err != nil {
		internal(c, err)
		return
	}
	items, err := pgx.CollectRows(rows, pgx.RowTo[observation])
	if err != nil {
		internal(c, err)
		return
	}
	if export {
		var buf bytes.Buffer
		w := csv.NewWriter(&buf)
		_ = w.Write([]string{"核账快照", "交易日", "代", "归档截止", "账户", "类型", "委托", "成交", "回执", "比对", "凭证 JSON"})
		for _, r := range items {
			raw, err := json.Marshal(r)
			if err != nil {
				internal(c, err)
				return
			}
			_ = w.Write([]string{pin, r.text("day"), r.text("generation"), r.text("cut"), r.text("account"), r.text("kind"), r.text("order"), r.text("execution"), r.text("receipt"), r.text("comparison"), string(raw)})
		}
		w.Flush()
		if err = w.Error(); err != nil {
			internal(c, err)
			return
		}
		c.Header("Content-Disposition", "attachment; filename=offline-reconciliation.csv")
		c.Data(200, "text/csv; charset=utf-8", buf.Bytes())
		return
	}
	c.JSON(200, gin.H{"configured": true, "run": id, "cut": pin, "at": at, "segments": terms, "confirmed": confirmed, "frozen": frozen, "summary": summary, "total": count, "differences": differences, "items": items[:min(len(items), 50)], "more": len(items) > 50})
}
