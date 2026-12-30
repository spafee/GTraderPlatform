package main

import (
	"encoding/json"
	"errors"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// Runtime proofs have no dependency on management ledgers. Only the inspector
// publishes account facts. A rotating observation is never a balance source.
func registerRun(r *gin.RouterGroup, a accounts) {
	r.GET("/run/accounts", func(c *gin.Context) {
		if actor(c).Role != "admin" && !nativeReader(c) {
			fail(c, 403, "没有交易账户查询权限")
		}
	}, a.runAccounts)
	r.GET("/run/records", require("accounts.read"), require("funds.read"), require("trades.read"), a.runRecords)
	r.GET("/run/business", requireAdmin, a.business)
	r.GET("/run/business/export", requireAdmin, require("funds.export"), func(c *gin.Context) {
		if c.Query("cut") == "" {
			fail(c, 409, "请先读取当前交易数据")
			return
		}
		release, err := guardCut(c.Request.Context())
		if err != nil {
			fail(c, 409, "交易数据已改变，请重新核对")
			return
		}
		defer release()
		c.Set("businessExport", true)
		a.business(c)
	})

}

func (a accounts) runAccounts(c *gin.Context) {
	id, _, ok := runtimeSource()
	if !ok {
		fail(c, 503, "未配置交易运行")
		return
	}
	if runtimeDay != "" {
		release, err := guardCut(c.Request.Context())
		if err != nil {
			fail(c, 409, "交易数据已改变，请重新核对")
			return
		}
		defer release()
	}
	rows, err := a.db.Query(c.Request.Context(), `SELECT account,count(*) OVER() FROM manager_v2_proofs
 WHERE run=$1 AND kind='funds' AND line>0 AND strpos(account,$2)>0 GROUP BY account ORDER BY account LIMIT 50`, id, c.Query("q"))
	if err != nil {
		internal(c, err)
		return
	}
	defer rows.Close()
	items := []gin.H{}
	var total int64
	for rows.Next() {
		var account string
		if err = rows.Scan(&account, &total); err != nil {
			internal(c, err)
			return
		}
		items = append(items, gin.H{"id": account, "name": "交易账户 " + account})
	}
	if rows.Err() != nil {
		internal(c, rows.Err())
		return
	}
	c.JSON(200, gin.H{"items": items, "total": total})
}

func (a accounts) runRecords(c *gin.Context) {
	id, _, ok := runtimeSource()
	if !ok {
		fail(c, 503, "未配置交易运行")
		return
	}
	if p := actor(c); p.Role == "operator" && !p.RunAccount {
		fail(c, 403, "管理用户组不能授权交易批次")
		return
	}
	kind := c.DefaultQuery("kind", "funds")
	switch kind {
	case "funds", "position", "order", "fill", "effective", "capital", "fifo":
	default:
		fail(c, 400, "无效的记录类型")
		return
	}
	after, e := strconv.ParseInt(c.DefaultQuery("after", "0"), 10, 64)
	if e != nil || after < 0 {
		fail(c, 400, "无效游标")
		return
	}
	ctx := c.Request.Context()
	tx, e := a.db.BeginTx(ctx, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly})
	if e != nil {
		internal(c, e)
		return
	}
	defer tx.Rollback(ctx)
	var at time.Time
	var frozen bool
	e = tx.QueryRow(ctx, "SELECT captured_at,(frozen OR confirmed<>segments) FROM manager_v2_checks WHERE run=$1", id).Scan(&at, &frozen)
	if errors.Is(e, pgx.ErrNoRows) {
		fail(c, 409, "等待交易进程结束与独立核账，当前没有已验证明细")
		return
	}
	if e != nil {
		internal(c, e)
		return
	}
	if (c.Query("basis") == "business" || c.GetBool("businessExport")) && (runtimeDay == "" || frozen || !at.Equal(runtimeCut)) {
		fail(c, 409, "交易数据已改变，请重新核对")
		return
	}
	cut := id + "-" + strconv.FormatInt(at.UnixMicro(), 10)
	if (after > 0 || c.Query("cut") != "") && c.Query("cut") != cut {
		fail(c, 409, "核账截止已变，请重新查询")
		return
	}
	p := actor(c)
	// Only explicit account grants apply. Demo group names cannot authorize a run.
	rows, e := tx.Query(ctx, `SELECT line,body,comparison FROM manager_v2_proofs
 WHERE run=$1 AND kind=$2 AND line>$3 AND ($4 OR account=ANY($5::text[]))
 AND ($6='' OR account=$6) AND ($7='' OR body->>'term'=$7)
 ORDER BY line LIMIT 51`, id, kind, after, p.AllAccounts, p.Accounts, c.Query("account"), c.Query("term"))
	if e != nil {
		internal(c, e)
		return
	}
	defer rows.Close()
	items := []gin.H{}
	var next, line int64
	for rows.Next() {
		if len(items) == 50 {
			next = line
			break
		}
		var body json.RawMessage
		var comparison string
		if e = rows.Scan(&line, &body, &comparison); e != nil {
			internal(c, e)
			return
		}
		items = append(items, gin.H{"record": body, "comparison": comparison})
	}
	if rows.Err() != nil {
		internal(c, rows.Err())
		return
	}
	c.JSON(200, gin.H{"run": id, "cut": cut, "checkedAt": at, "frozen": frozen, "items": items, "next": next})
}
