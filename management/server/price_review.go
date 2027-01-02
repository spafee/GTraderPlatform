package main

import (
	"context"
	"errors"
	"slices"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// All editors (including bulk import and version recovery) hold the draft
// row lock before taking any review locks. Superseded snapshots stay visible.
func submitPrice(ctx context.Context, tx pgx.Tx, user, reason string, row opsRecord) error {
	f := row.Fields
	if _, err := tx.Exec(ctx, `UPDATE manager_price_reviews SET state='stale',reviewed_at=now(),note='已由新提交替代',replaced_by=NULLIF($3,'')
 WHERE contract=$1 AND day=$2 AND state='pending'`, f["contract"], f["day"], requestID(ctx)); err != nil {
		return err
	}
	_, err := tx.Exec(ctx, `INSERT INTO manager_price_reviews(contract,day,draft,base,prevclose,prevsettle,settlement,applicant,reason,apply_request)
 SELECT d.contract,d.day,d.version,coalesce(p.version,0),d.prevclose,d.prevsettle,d.settlement,$3,$4,NULLIF($5,'')
 FROM manager_ops_priceinput d LEFT JOIN manager_ops_price p USING(contract,day) WHERE d.contract=$1 AND d.day=$2`, f["contract"], f["day"], user, reason, requestID(ctx))
	return err
}

func listPriceReviews(c *gin.Context, db *pgxpool.Pool) {
	if !actor(c).Can("reference.write") && !actor(c).Can("review") {
		fail(c, 403, "缺少价格维护或复核权限")
		return
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	state := c.DefaultQuery("state", "pending")
	id, e := strconv.ParseInt(c.DefaultQuery("id", "0"), 10, 64)
	if e != nil || id < 0 || state != "pending" && state != "history" && state != "all" {
		fail(c, 400, "请核对复核编号和状态")
		return
	}
	var data []byte
	err := db.QueryRow(c.Request.Context(), `WITH filtered AS (
 SELECT * FROM manager_price_reviews WHERE ($1::bigint=0 OR id=$1)
 AND ($2='all' OR ($2='pending')=(state='pending'))
 ), page AS (SELECT * FROM filtered ORDER BY id DESC LIMIT $3 OFFSET $4)
 SELECT jsonb_build_object('total',(SELECT count(*) FROM filtered),'items',coalesce(jsonb_agg(
 jsonb_build_object('id',r.id::text,'contract',r.contract,'day',to_char(r.day,'YYYY-MM-DD'),
 'draft',r.draft,'base',r.base,'settlement',r.settlement::text,'prevclose',r.prevclose::text,'prevsettle',r.prevsettle::text,
 'current',p.settlement::text,'currentVersion',p.version,'applicant',r.applicant,'reason',r.reason,
 'state',r.state,'reviewer',r.reviewer,'note',r.note,'submittedAt',r.submitted_at,'reviewedAt',r.reviewed_at)
 ORDER BY r.id DESC),'[]'::jsonb)) FROM page r LEFT JOIN manager_ops_price p USING(contract,day)`, id, state, size, offset).Scan(&data)
	if err != nil {
		internal(c, err)
		return
	}
	c.Data(200, "application/json; charset=utf-8", data)
}

func priceGrant(ctx context.Context, tx pgx.Tx, user, permission string) error {
	if user == "admin" {
		return nil
	}
	var allowed bool
	err := tx.QueryRow(ctx, `SELECT u.enabled AND NOT u.locked AND NOT u.must_change AND r.permissions @> ARRAY['reference.read',$2::text]
 FROM manager_users u JOIN manager_user_groups g ON g.name=u.group_name JOIN manager_roles r ON r.name=g.role_name
 WHERE u.username=$1 FOR SHARE OF u,g,r`, user, permission).Scan(&allowed)
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		return err
	}
	if !allowed {
		return policyIssue{403, "操作员已失去价格维护或复核权限"}
	}
	return nil
}

type priceDecision struct {
	Decision string `json:"decision"`
	Reason   string `json:"reason"`
}

func reviewPrice(c *gin.Context, db *pgxpool.Pool) {
	var in priceDecision
	if readBody(c, &in) {
		decidePrices(c, db, in, []string{c.Param("id")})
	}
}

func reviewPriceBatch(c *gin.Context, db *pgxpool.Pool) {
	var in struct {
		priceDecision
		IDs []string `json:"ids"`
	}
	if !readBody(c, &in) {
		return
	}
	if len(in.IDs) < 2 || len(in.IDs) > 100 {
		fail(c, 400, "每批请选择 2 至 100 条价格申请")
		return
	}
	decidePrices(c, db, in.priceDecision, in.IDs)
}

func decidePrices(c *gin.Context, db *pgxpool.Pool, in priceDecision, keys []string) {
	in.Reason = strings.TrimSpace(in.Reason)
	if in.Decision != "approved" && in.Decision != "rejected" || !validText(in.Reason, 200) {
		fail(c, 400, "请核对复核结论和原因")
		return
	}
	ids := make([]int64, len(keys))
	for i, key := range keys {
		id, err := strconv.ParseInt(key, 10, 64)
		if err != nil || id < 1 || strconv.FormatInt(id, 10) != key {
			fail(c, 400, "请核对复核编号")
			return
		}
		ids[i] = id
	}
	// Keep duplicate detection and per-request error reporting deterministic.
	slices.Sort(ids)
	if len(slices.Compact(ids)) != len(keys) {
		fail(c, 400, "复核编号重复")
		return
	}
	user := actor(c).Username
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		if len(ids) > 1 {
			// Match bulk import and preview: opsTable.target joins contract
			// and ISO date, then Go compares bytes. Lock all drafts before
			// any review row, regardless of the order of the applications.
			tag, err := tx.Exec(ctx, `SELECT d.contract
 FROM manager_price_reviews r JOIN manager_ops_priceinput d USING(contract,day)
 WHERE r.id=ANY($1::bigint[])
 ORDER BY (d.contract || ' / ' || to_char(d.day,'YYYY-MM-DD')) COLLATE "C"
 FOR UPDATE OF d`, ids)
			if err != nil {
				return err
			}
			if tag.RowsAffected() != int64(len(ids)) {
				return pgx.ErrNoRows
			}
		}
		for _, id := range ids {
			if err := decidePrice(ctx, tx, user, in, id); err != nil {
				var issue policyIssue
				if len(ids) > 1 && errors.As(err, &issue) {
					issue.message = "申请 #" + strconv.FormatInt(id, 10) + " · " + issue.message + "，整批未处理"
					return issue
				}
				return err
			}
		}
		return nil
	})
	if errors.Is(err, pgx.ErrNoRows) {
		fail(c, 404, "未找到该结算价申请")
		return
	}
	if err != nil {
		policyFail(c, err)
		return
	}
	c.JSON(200, gin.H{"state": in.Decision})
}

func decidePrice(ctx context.Context, tx pgx.Tx, user string, in priceDecision, id int64) error {
	var contract, day, applicant, state, mark string
	var draft, base, current int
	err := tx.QueryRow(ctx, `SELECT d.contract,to_char(d.day,'YYYY-MM-DD'),d.version
 FROM manager_price_reviews r JOIN manager_ops_priceinput d USING(contract,day) WHERE r.id=$1 FOR UPDATE OF d`, id).Scan(&contract, &day, &current)
	if err != nil {
		return err
	}
	err = tx.QueryRow(ctx, `SELECT applicant,state,draft,base,settlement::text FROM manager_price_reviews WHERE id=$1 FOR UPDATE`, id).Scan(&applicant, &state, &draft, &base, &mark)
	if err != nil {
		return err
	}
	if applicant == user {
		return policyIssue{403, "提交人不能复核自己的结算价"}
	}
	if state != "pending" || current != draft {
		return policyIssue{409, "该价格已处理或被新版本替代"}
	}
	if err := priceGrant(ctx, tx, user, "review"); err != nil {
		return err
	}
	var published *int
	if in.Decision == "approved" {
		if err := priceGrant(ctx, tx, applicant, "reference.write"); err != nil {
			return err
		}
		// Use the same tick and daily price band as settlement. Exact numeric
		// checks avoid any float conversion of the submitted values.
		var valid bool
		err = tx.QueryRow(ctx, `SELECT mod($3::text::numeric,c.tick)=0 AND $3::text::numeric BETWEEN l.lowerlimit AND l.upperlimit AND c.expires >= l.day
 FROM manager_ops_contract c JOIN manager_ops_rule l ON c.code=l.contract
 WHERE c.code=$1 AND l.day=$2 FOR SHARE OF c,l`, contract, day, mark).Scan(&valid)
		if err != nil && !errors.Is(err, pgx.ErrNoRows) {
			return err
		}
		if !valid {
			return policyIssue{409, "请核对合约到期日、最小变动价位及当日涨跌停范围，缺少交易规则不能通过"}
		}
		sql := `INSERT INTO manager_ops_price(contract,day,prevclose,prevsettle,settlement)
 SELECT contract,day,prevclose,prevsettle,settlement FROM manager_price_reviews WHERE id=$1 ON CONFLICT DO NOTHING`
		if base != 0 {
			sql = `UPDATE manager_ops_price p SET prevclose=r.prevclose,prevsettle=r.prevsettle,settlement=r.settlement,version=p.version+1
 FROM manager_price_reviews r WHERE r.id=$1 AND p.contract=r.contract AND p.day=r.day AND p.version=r.base`
		}
		err = tx.QueryRow(ctx, sql+" RETURNING version", id).Scan(&published)
		if errors.Is(err, pgx.ErrNoRows) {
			return policyIssue{409, "已发布的价格版本发生变化，请重新提交"}
		}
		if err != nil {
			return err
		}
	}
	if _, err = tx.Exec(ctx, `UPDATE manager_price_reviews SET state=$2,reviewer=$3,note=$4,reviewed_at=now(),review_request=NULLIF($5,''),published_version=$6 WHERE id=$1`, id, in.Decision, user, in.Reason, requestID(ctx), published); err != nil {
		return err
	}
	return audit(ctx, tx, user, "复核结算价", contract+" / "+day, in.Reason, gin.H{"base": base}, gin.H{"id": strconv.FormatInt(id, 10), "applicant": applicant, "draft": draft, "settlement": mark, "decision": in.Decision, "publishedVersion": published})
}
