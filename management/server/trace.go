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

// ruleTrace reads both decisions and the applicable rule in one snapshot.
// Selection is not proof that an order or a valuation actually used it.
func (a accounts) ruleTrace(c *gin.Context) {
	key := c.Query("requestId")
	if !traceID.MatchString(key) {
		fail(c, 400, "请求编号无效")
		return
	}
	var data []byte
	err := a.db.QueryRow(c.Request.Context(), `SELECT jsonb_build_object(
 'id',r.id::text,'setting',r.setting,'market',r.market,'day',to_char(r.day,'YYYY-MM-DD'),
 'state',r.state,'draft',r.draft,'base',r.base::text,'prior',trim_scale(r.prior)::text,'amount',trim_scale(r.amount)::text,
 'applicant',r.applicant,'reason',r.reason,'submittedAt',r.submitted_at,'applyRequest',coalesce(r.apply_request,''),
 'reviewer',r.reviewer,'note',r.note,'reviewedAt',r.reviewed_at,'reviewRequest',coalesce(r.review_request,''),
 'tradeDay',$2::text,'activeID',coalesce(active.id::text,''),'activeValue',trim_scale(active.amount)::text)
 FROM manager_market_rules r LEFT JOIN LATERAL (
  SELECT id,amount FROM manager_market_rules WHERE market=r.market AND setting=r.setting
   AND day<=$2::text::date AND state='approved' ORDER BY day DESC,id DESC LIMIT 1
 ) active ON true WHERE r.apply_request=$1 OR r.review_request=$1`, key, tradeDay).Scan(&data)
	if err == pgx.ErrNoRows {
		fail(c, 404, "没有可核对的市场参数请求记录")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	c.Data(200, "application/json; charset=utf-8", data)
}

// Price history and the current publication share a single statement snapshot.
// A replacement request is a forward link, never a review or a new publication.
func (a accounts) priceTrace(c *gin.Context) {
	if !actor(c).Can("reference.write") && !actor(c).Can("review") {
		fail(c, 403, "缺少价格维护或复核权限")
		return
	}
	key, target := c.Query("requestId"), c.Query("target")
	if !traceID.MatchString(key) || target != "" && !validText(target, 200) {
		fail(c, 400, "请求编号或查询对象无效")
		return
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	var data []byte
	err := a.db.QueryRow(c.Request.Context(), `WITH matched AS (
 SELECT r.* FROM manager_price_reviews r
 WHERE (r.apply_request=$1 OR r.review_request=$1)
 AND ($2='' OR r.contract||' / '||to_char(r.day,'YYYY-MM-DD')=$2)
 ), page AS (SELECT * FROM matched ORDER BY id DESC LIMIT $3 OFFSET $4)
 SELECT jsonb_build_object('total',(SELECT count(*) FROM matched),'items',coalesce(jsonb_agg(
 jsonb_build_object('id',r.id::text,'contract',r.contract,'day',to_char(r.day,'YYYY-MM-DD'),
 'draft',r.draft,'base',r.base,'settlement',r.settlement::text,'prevclose',r.prevclose::text,'prevsettle',r.prevsettle::text,
 'state',r.state,'applicant',r.applicant,'reason',r.reason,'submittedAt',r.submitted_at,
 'reviewer',r.reviewer,'note',r.note,'reviewedAt',r.reviewed_at,
 'applyRequest',coalesce(r.apply_request,''),'reviewRequest',coalesce(r.review_request,''),'replacedBy',coalesce(r.replaced_by,''),
 'publishedVersion',r.published_version,'currentVersion',p.version,'current',p.settlement::text)
 ORDER BY r.id DESC),'[]'::jsonb)) FROM page r LEFT JOIN manager_ops_price p USING(contract,day)`, key, target, size, offset).Scan(&data)
	if err != nil {
		internal(c, err)
		return
	}
	c.Data(200, "application/json; charset=utf-8", data)
}
