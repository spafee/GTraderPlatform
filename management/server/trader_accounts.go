package main

import (
	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// A business association is not a login session. Report current eligibility
// separately from the independent receipt and per-order checks.
func (a accounts) traderAccounts(c *gin.Context) {
	trader, day, after := c.Query("trader"), c.Query("day"), c.Query("after")
	if !bindingCode.MatchString(trader) || !opsDate(day) || after != "" && !idPattern.MatchString(after) {
		fail(c, 400, "请核对交易员、交易日和分页起点")
		return
	}
	type item struct {
		ID            string `json:"id"`
		Name          string `json:"name"`
		Master        string `json:"master"`
		Status        string `json:"status"`
		Authorization string `json:"authorization"`
	}
	rows, err := a.db.Query(c.Request.Context(), `SELECT a.id,a.name,coalesce(a.parent_id,a.id),a.status,
 CASE WHEN a.purpose<>'交易账户' THEN '非交易用途'
 WHEN m.id IS NULL OR m.ends<$2::date OR m.revokes IS NOT NULL THEN '无有效授权'
 WHEN m.account_version NOT BETWEEN a.grant_floor AND a.version THEN '账户已变更'
 WHEN x.receipt IS NULL THEN '待离线接收'
 ELSE '已接收，须逐单核验' END
 FROM manager_account_traders t JOIN `+tradingAccountsSQL+` a ON a.id=t.account_id
 LEFT JOIN LATERAL(SELECT * FROM manager_mandates m WHERE m.account=a.id AND m.state='approved' AND m.starts<=$2::date
 AND NOT EXISTS(SELECT FROM manager_mandates r WHERE r.account=a.id AND r.state='approved' AND r.revokes IS NOT NULL AND r.starts<=$2::date AND r.id>m.id)
 ORDER BY starts DESC,id DESC LIMIT 1)m ON true
 LEFT JOIN manager_offline_permissions x ON x.command=m.command AND x.mandate=m.id AND x.account=a.id AND x.payload=to_jsonb(m)
 WHERE t.trader=$1 AND a.id>$3 ORDER BY a.id LIMIT 51`, trader, day, after)
	if err != nil {
		internal(c, err)
		return
	}
	items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[item])
	if err != nil {
		internal(c, err)
		return
	}
	next := ""
	if len(items) > 50 {
		next = items[49].ID
		items = items[:50]
	}
	c.JSON(200, gin.H{"accounts": items, "next": next})
}
