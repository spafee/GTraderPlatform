package main

import (
	"context"
	_ "embed"
	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"regexp"
)

//go:embed trace.sql
var traceSchema string

func requestID(ctx context.Context) string {
	meta, _ := ctx.Value(auditKey{}).(auditRequest)
	return meta.id
}

var traceID = regexp.MustCompile("^[A-Z2-7]{26,80}$")

func (a accounts) trace(c *gin.Context) {
	id := c.Query("requestId")
	if !traceID.MatchString(id) {
		fail(c, 400, "请求编号无效")
		return
	}
	rows, err := a.db.Query(c.Request.Context(), `SELECT * FROM (
 SELECT v.market,coalesce(r.day,v.day)::text AS day,'plan-'||v.id AS origin,
 coalesce('run-'||r.id,'') AS batch, coalesce(i.step,'') AS step,
 coalesce(i.nonce::text,'') AS command,i.response IS NOT NULL AS received
 FROM manager_market_versions v
 LEFT JOIN manager_market_runs r ON r.version=v.id
 LEFT JOIN manager_market_intents i ON i.run=r.id
 WHERE v.request_id=$1
 UNION ALL
 SELECT j.market,coalesce(j.data->>'day',''),'revision-'||j.id,'','revise',
 coalesce(i.nonce::text,''),h.job IS NOT NULL
 FROM manager_revision_jobs j LEFT JOIN manager_revision_intents i ON i.job=j.id
 LEFT JOIN manager_revision_receipts h ON h.job=i.job AND h.nonce=i.nonce
 WHERE j.request_id=$1
 ) q ORDER BY day DESC,origin,batch,step LIMIT 101`, id)
	if err != nil {
		internal(c, err)
		return
	}
	items, err := pgx.CollectRows(rows, pgx.RowToMap)
	if err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{"items": items[:min(100, len(items))], "more": len(items) > 100})
}
