package main

import (
	"context"
	"fmt"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// All SQL fragments are private metadata. Even grouping names and period
// types are selected from a closed catalog; user filter values are bound.
const reportAccounts = `WITH visible AS NOT MATERIALIZED (
  SELECT id,group_name AS team FROM manager_accounts WHERE ` + accountScopeSQL + `
), parameters AS (SELECT $4::text::date AS start_day,$5::text::date AS end_day,$6::boolean AS detail), `

const reportHistorical = `SELECT h.trade_day AS day,h.account_id AS account,v.team,'CNY'::text AS currency,
   h.equity,h.margin,h.pnl,1::bigint AS samples
 FROM manager_history h JOIN visible v ON h.account_id=v.id CROSS JOIN parameters d
 WHERE h.trade_day BETWEEN d.start_day AND d.end_day
 AND NOT EXISTS(SELECT FROM manager_fund_balances b WHERE b.account_id=h.account_id AND b.currency='CNY' AND b.day=h.trade_day)`

const reportMonthly = ` AND NOT EXISTS(SELECT FROM selected_months m WHERE m.account_id=h.account_id AND h.trade_day BETWEEN m.first_day AND m.day)
 UNION ALL SELECT m.day,m.account_id,v.team,'CNY',m.equity,m.margin,m.pnl,m.samples
 FROM selected_months m JOIN visible v ON m.account_id=v.id`

const reportCurrent = ` UNION ALL SELECT b.day,b.account_id,v.team,'CNY',b.equity,b.margin,b.pnl,1::bigint
 FROM manager_fund_balances b JOIN visible v ON b.account_id=v.id CROSS JOIN parameters d
 WHERE b.day BETWEEN d.start_day AND d.end_day AND b.currency='CNY'`

const reportFunds = `SELECT b.day,b.account_id AS account,v.team,b.currency,b.equity,b.margin,b.balance,b.available,
 b.held,b.fee,b.realized,b.unrealized,b.prev_equity,b.pnl,
 to_char(b.updated_at AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"') AS updatedAt,
 CASE WHEN b.currency='CNY' THEN 1 ELSE fx.rate END AS fxRate,
 CASE u.rounding WHEN 'half_up' THEN round(x.n,u.digits)
    WHEN 'truncate' THEN trunc(x.n,u.digits)
    WHEN 'half_even' THEN CASE WHEN mod(abs(x.n)*power(10::numeric,u.digits),2)=0.5 THEN trunc(x.n,u.digits) ELSE round(x.n,u.digits) END
 END AS base_equity
 FROM manager_fund_balances b JOIN visible v ON v.id=b.account_id CROSS JOIN parameters d
 LEFT JOIN manager_ops_fx fx ON fx.base=b.currency AND fx.quote='CNY' AND fx.day=b.day AND fx.basis='settlement'
 LEFT JOIN manager_ops_currency u ON u.code='CNY'
 CROSS JOIN LATERAL (SELECT b.equity*CASE WHEN b.currency='CNY' THEN 1 ELSE fx.rate END AS n) x
 WHERE b.day BETWEEN d.start_day AND d.end_day`

const reportFills = `SELECT o.day,o.account_id AS account,v.team,o.market,o.product,o.contract,o.side,o.strategy,o.venue,
 coalesce(o.currency,'未标明') AS currency,o.order_id AS orderId,coalesce(f.fill_id,'') AS fillId,
 f.raw_quantity AS rawLots,f.raw_price AS rawPrice,f.price,o.multiplier,f.status AS fillStatus,o.status AS orderStatus,o.cutoff,
 coalesce(f.quantity,0) AS lots,
 CASE WHEN coalesce(f.quantity,0)=0 THEN 0 ELSE f.price*f.quantity*o.multiplier END AS amount,
 CASE WHEN row_number() OVER w=1 THEN 1 ELSE 0 END AS order_count,
 CASE WHEN row_number() OVER w=1 AND o.canceled>0 THEN 1 ELSE 0 END AS cancel_count,
 CASE WHEN row_number() OVER w=1 THEN o.quantity ELSE 0 END AS ordered
 FROM manager_trade_orders o JOIN visible v ON v.id=o.account_id CROSS JOIN parameters d
 LEFT JOIN manager_trade_fills f USING(source,day,account_id,order_id)
 WHERE o.source='simulation' AND o.day BETWEEN d.start_day AND d.end_day
 WINDOW w AS (PARTITION BY o.day,o.account_id,o.order_id ORDER BY f.fill_id)`

const reportPositionRows = `SELECT f.day,f.account_id AS account,v.team,f.market,f.product,f.contract,
 CASE f.side WHEN '买开' THEN '多' ELSE '空' END AS side,coalesce(f.currency,'未标明') AS currency,
 round(sum(f.quantity*f.price)/sum(f.quantity),8) AS avgPrice,f.multiplier,f.cutoff,
 sum(f.quantity) AS lots,sum(f.quantity*f.price*f.multiplier) AS cost
 FROM manager_trade_fills f JOIN visible v ON v.id=f.account_id CROSS JOIN parameters d
 WHERE f.source='simulation' AND f.day BETWEEN d.start_day AND d.end_day AND f.quantity>0
 GROUP BY f.day,f.account_id,v.team,f.market,f.product,f.contract,f.side,f.currency,f.multiplier,f.cutoff`

const reportDifferences = `SELECT f.day,f.account_id AS account,v.team,f.market,f.product,f.contract,f.side,
 f.status AS state,f.fill_id AS fillId,f.price,f.counter_price AS counterPrice,f.reason,f.cutoff,
 f.quantity-f.counter_quantity AS lot_gap
 FROM manager_trade_reconciliation f JOIN visible v ON v.id=f.account_id CROSS JOIN parameters d
 WHERE f.source='simulation' AND f.day BETWEEN d.start_day AND d.end_day`

// Shared cases count once. Check both current group authority and frozen
// membership, so a later transfer cannot disclose a former member's history.
const reportRiskEvents = `SELECT r.day,r.source AS riskSource,r.scope AS riskScope,r.target AS riskTarget,
 CASE WHEN r.scope='group' THEN r.target ELSE v.team END AS team,
 r.currency,r.kind AS riskAction,r.state,r.id AS caseId
 FROM manager_risk_cases r CROSS JOIN parameters d
 LEFT JOIN visible v ON r.scope<>'group' AND v.id=r.target
 WHERE r.day BETWEEN d.start_day AND d.end_day AND (
 (r.scope='account' AND v.id IS NOT NULL) OR (
 ((r.scope='group' AND ($1 OR r.target=ANY($2::text[]))) OR
 (r.scope='family' AND ($1 OR v.team=ANY($2::text[])) AND EXISTS (
 SELECT FROM manager_accounts a WHERE a.id=v.id AND a.level='主账户')
 AND NOT EXISTS (SELECT FROM manager_accounts child WHERE child.parent_id=v.id
 AND NOT EXISTS (SELECT FROM visible cv WHERE cv.id=child.id))))
 AND jsonb_typeof(r.observation->'members')='array' AND r.observation->'members'<>'[]'::jsonb
 AND NOT EXISTS (SELECT FROM jsonb_array_elements(CASE WHEN jsonb_typeof(r.observation->'members')='array'
 THEN r.observation->'members' ELSE '[]'::jsonb END) member
 WHERE NOT EXISTS (SELECT FROM visible mv WHERE mv.id=member->>'id'))))`

const reportTrials = `SELECT t.day,t.target AS account,v.team,t.kind AS scope,coalesce(a.state,'pending') AS state,
 t.id AS batchId,(t.statement->'summary'->>'issues')::integer AS issues
 FROM manager_settlement_trials t JOIN visible v ON v.id=t.target CROSS JOIN parameters d
 LEFT JOIN manager_settlement_reviews a ON a.trial_id=t.id
 WHERE t.scope='account' AND t.members=ARRAY[t.target] AND t.day BETWEEN d.start_day AND d.end_day`

func (q reportQuery) wholeMonths() bool {
	end, _ := time.Parse(time.DateOnly, q.To)
	return strings.HasSuffix(q.From, "-01") && end.AddDate(0, 0, 1).Day() == 1
}

func (q reportQuery) source(prepared bool) (prefix, src string) {
	prefix = reportAccounts
	switch q.Kind {
	case "daily", "risk", "monthly":
		src = reportHistorical
		if prepared && q.Kind == "monthly" && !q.Detail {
			if q.wholeMonths() {
				// reportSnapshot verifies no current book overlaps this
				// interval. No history scan is needed, even for sparse months.
				src = `SELECT m.day,m.account_id AS account,v.team,'CNY'::text AS currency,m.equity,m.margin,m.pnl,m.samples
                FROM manager_report_months m JOIN visible v ON v.id=m.account_id CROSS JOIN parameters d
                WHERE m.month BETWEEN d.start_day AND d.end_day`
				return
			}
			// Month summaries may cover only dates wholly contained in the
			// requested range, with no overlap with a newer same-day book.
			prefix += ` selected_months AS MATERIALIZED (
       SELECT m.* FROM manager_report_months m CROSS JOIN parameters d
       WHERE m.first_day>=d.start_day AND m.day<=d.end_day
       AND NOT EXISTS(SELECT FROM manager_fund_balances b WHERE b.account_id=m.account_id AND b.currency='CNY'
            AND b.day BETWEEN m.first_day AND m.day)), `
			src += reportMonthly
		}
		src += reportCurrent
		if q.Kind == "monthly" && !q.Detail && !prepared {
			// If refresh is pending, reduce to account-months before the
			// dynamic group and ending-balance windows. Do not sort a full
			// year of daily snapshots by formatted date strings.
			src = `SELECT date_trunc('month',day::timestamp)::date AS day,account,team,currency,
                (array_agg(equity ORDER BY day DESC))[1] AS equity,
                (array_agg(margin ORDER BY day DESC))[1] AS margin,
                sum(pnl) AS pnl,sum(samples) AS samples
              FROM (` + src + `) daily GROUP BY date_trunc('month',day::timestamp)::date,account,team,currency`
		}
	case "funds", "fees", "pnl":
		src = reportFunds
	case "riskEvents":
		src = reportRiskEvents
	case "settlement":
		src = reportTrials
	case "positions", "fills", "differences":
		facts := map[string]string{"positions": reportPositionRows, "fills": reportFills, "differences": reportDifferences}[q.Kind]
		if runtimeDay != "" {
			facts = strings.ReplaceAll(facts, "source='simulation'", "source='platform'")
		}
		src = `SELECT x.*,coalesce(e.region,'未分类') AS region,coalesce(r.country,'未分类') AS country
      FROM (` + facts + `) x LEFT JOIN manager_ops_exchange e ON x.market=e.code LEFT JOIN manager_ops_region r ON r.code=e.region`
	}
	return
}

type reportStatement struct {
	columns               []reportColumn
	sql, count, withTotal string
	args                  []any
}

func (q reportQuery) build(k reportKind, p principal, prepared bool) reportStatement {
	prefix, src := q.source(prepared)
	args := append(p.scopeArgs(), q.From, q.To, q.Detail, q.Period)
	orgField, orgJoin := "", ""
	if source := runReportSource(q.Kind); source != "" {
		run, _, _ := runtimeSource()
		src = source
		args = append(args, run)
	} else if q.Detail || slices.Contains(q.Groups, "groupType") || q.Filters["groupType"] != "" {
		orgField = ",coalesce(org.kind,'未分类') AS groupType"
		orgJoin = " LEFT JOIN manager_account_groups org ON org.name=facts.team AND ($1 OR org.name=ANY($2::text[]))"
	}
	prefix += `base AS (SELECT facts.*` + orgField + `,to_char(date_trunc($7::text,day::timestamp),'YYYY-MM-DD') AS period FROM (` + src + `) facts` + orgJoin + `),
 filtered AS (SELECT * FROM base WHERE true`
	for _, d := range k.Dimensions {
		if val := q.Filters[d.Key]; val != "" {
			args = append(args, val)
			prefix += fmt.Sprintf(" AND %s=$%d", d.sql, len(args))
		}
	}
	prefix += ") "
	columns := []reportColumn{}
	if q.Detail {
		columns = append(columns, k.Dimensions...)
		columns = append(columns, k.details...)
	} else {
		for _, key := range q.Groups {
			col, _ := k.dimension(key)
			columns = append(columns, col)
		}
	}
	projections, group := []string{}, []string{}
	for _, c := range columns {
		projections = append(projections, "coalesce(("+c.sql+")::text,'')")
		group = append(group, c.sql)
	}
	// Different fact grains are never joined on account alone. Closing
	// balances use the last observation per account in each selected group.
	partitions := append([]string{}, group...)
	if !q.Detail {
		partitions = append(partitions, "account")
	}
	if q.Kind == "positions" {
		partitions = append(partitions, "market", "contract", "side", "currency")
	}
	extra := ""
	switch q.Kind {
	case "daily", "monthly", "funds", "positions", "risk":
		part := "PARTITION BY " + strings.Join(partitions, ",")
		extra = ",row_number() OVER (" + part + " ORDER BY day DESC) AS last_n"
		if q.Kind == "risk" {
			extra += ",row_number() OVER (" + part + " ORDER BY day) AS first_n,count(*) OVER (" + part + ") AS observations,max(equity) OVER (" + part + " ORDER BY day) AS peak"
		}
	}
	order := strings.Join(group, ",")
	if q.Detail {
		order = "day," + k.identity
	}
	count := "SELECT count(*) FROM filtered"
	if !q.Detail {
		count = "SELECT count(*) FROM (SELECT 1 FROM filtered GROUP BY " + order + ") s"
	}
	detailFast := q.Detail && (q.Kind == "daily" || q.Kind == "monthly")
	for _, c := range k.Metrics {
		expr := c.sql
		if detailFast {
			expr = map[string]string{"equity": "equity", "margin": "margin", "usage": "CASE WHEN equity>0 THEN round(100*margin/equity,4) END", "pnl": "pnl", "samples": "samples", "accounts": "1"}[c.Key]
		}
		projections = append(projections, "coalesce(("+expr+")::text,'')")
	}
	selectList := "SELECT " + strings.Join(projections, ",")
	var tail string
	if detailFast {
		tail = " FROM filtered"
	} else {
		if q.Detail {
			group = append(group, "day", k.identity)
		}
		tail = " FROM (SELECT filtered.*" + extra + " FROM filtered) valueset GROUP BY " + strings.Join(group, ",")
	}
	tail += " ORDER BY " + order
	return reportStatement{
		columns: append(columns, k.Metrics...), sql: prefix + selectList + tail,
		count: prefix + count, withTotal: prefix + selectList + ",count(*) OVER()::text" + tail, args: args,
	}
}

func scanReportRow(rows pgx.Rows, n int) ([]string, error) {
	values := make([]string, n)
	pointers := make([]any, n)
	for i := range values {
		pointers[i] = &values[i]
	}
	return values, rows.Scan(pointers...)
}

type reportRequest struct {
	Query    reportQuery `json:"query"`
	Revision string      `json:"revision"`
	Page     int         `json:"page"`
	Size     int         `json:"size"`
}
type reportResult struct {
	Columns  []reportColumn      `json:"columns"`
	Items    []map[string]string `json:"items"`
	Page     int                 `json:"page"`
	Size     int                 `json:"size"`
	Total    int                 `json:"total"`
	Revision string              `json:"revision"`
	Note     string              `json:"note"`
}

func (s reportService) query(c *gin.Context) {
	var in reportRequest
	if !readBody(c, &in) {
		return
	}
	if in.Page == 0 {
		in.Page = 1
	}
	if in.Size == 0 {
		in.Size = 20
	}
	if in.Page < 1 || in.Page > 1000000 || in.Size < 1 || in.Size > 100 {
		fail(c, 400, "分页参数无效")
		return
	}
	user := actor(c)
	k, err := in.Query.validate(user)
	if err != nil {
		reportFail(c, err)
		return
	}
	ctx, cancel := context.WithTimeout(c.Request.Context(), 15*time.Second)
	defer cancel()
	result := reportResult{Items: []map[string]string{}, Page: in.Page, Size: in.Size, Note: k.Note}
	err = pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		if _, err := tx.Exec(ctx, "SET LOCAL work_mem='16MB'; SET LOCAL statement_timeout='14s'"); err != nil {
			return err
		}
		snap, err := reportSnapshot(ctx, tx, user, k, in.Query)
		if err != nil {
			return err
		}
		if in.Revision != "" && in.Revision != snap.revision {
			return errReportChanged
		}
		st := in.Query.build(k, user, snap.prepared)
		result.Revision = snap.revision
		result.Columns = st.columns
		// Count grouped results after aggregation in the same pass.
		// Detail reads keep a separate index-friendly count and LIMIT.
		sql := st.withTotal
		fields := len(st.columns) + 1
		if in.Query.Detail {
			if err := tx.QueryRow(ctx, st.count, st.args...).Scan(&result.Total); err != nil {
				return err
			}
			if result.Total <= (in.Page-1)*in.Size {
				return nil
			}
			sql = st.sql
			fields = len(st.columns)
		}
		sql += fmt.Sprintf(" LIMIT %d OFFSET %d", in.Size, (in.Page-1)*in.Size)
		rows, err := tx.Query(ctx, sql, st.args...)
		if err != nil {
			return err
		}
		defer rows.Close()
		for rows.Next() {
			vals, err := scanReportRow(rows, fields)
			if err != nil {
				return err
			}
			if !in.Query.Detail && result.Total == 0 {
				result.Total, err = strconv.Atoi(vals[len(vals)-1])
				if err != nil {
					return err
				}
			}
			row := make(map[string]string, len(vals))
			for i, col := range st.columns {
				row[col.Key] = vals[i]
			}
			result.Items = append(result.Items, row)
		}
		if err := rows.Err(); err != nil {
			return err
		}
		if !in.Query.Detail && in.Page > 1 && len(result.Items) == 0 {
			return tx.QueryRow(ctx, st.count, st.args...).Scan(&result.Total)
		}
		return nil
	})
	if err != nil {
		reportFail(c, err)
		return
	}
	c.JSON(200, result)
}

func (s reportService) options(c *gin.Context) {
	p := actor(c)
	var groups []string
	err := s.db.QueryRow(c.Request.Context(), `SELECT ARRAY(SELECT DISTINCT group_name FROM manager_accounts WHERE `+accountScopeSQL+` ORDER BY group_name)`, p.scopeArgs()...).Scan(&groups)
	if err != nil {
		reportFail(c, err)
		return
	}
	kinds := slices.DeleteFunc(slices.Clone(availableReports(p)), func(k reportKind) bool { return !k.allowed(p) })
	c.JSON(200, gin.H{"groups": groups, "kinds": kinds, "canExport": p.Can("report.export")})
}
