package main

import (
	_ "embed"
	"encoding/json"
	"errors"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

//go:embed trades.sql
var tradesSQL string

func (a accounts) trades(c *gin.Context) {
	ids := c.QueryArray("account")
	if len(ids) != 1 || !idPattern.MatchString(ids[0]) {
		fail(c, 400, "请指定单个账户编号")
		return
	}
	var orders, fills, positions json.RawMessage
	err := a.db.QueryRow(c.Request.Context(), tradesSQL, append([]any{ids[0]}, actor(c).scopeArgs()...)...).Scan(&orders, &fills, &positions)
	if errors.Is(err, pgx.ErrNoRows) {
		fail(c, 404, "账户不存在")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{
		"account": ids[0], "asOf": tradeDay + "T15:00:00+08:00",
		"orders": orders, "fills": fills, "positions": positions,
	})
}
