package main

import (
	"strconv"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type portfolioRow struct {
	Stream     string       `json:"stream"`
	Market     string       `json:"market"`
	Account    string       `json:"account"`
	Product    string       `json:"product"`
	Contract   string       `json:"contract"`
	Currency   string       `json:"currency"`
	Allocation string       `json:"allocation"`
	Day        string       `json:"day"`
	Version    string       `json:"version"`
	Position   string       `json:"position"`
	Balance    string       `json:"balance"`
	Margin     string       `json:"margin"`
	Available  string       `json:"available"`
	State      string       `json:"state"`
	Backlog    postingQueue `json:"backlog"`
}
type portfolioTotal struct {
	Account    string `json:"account"`
	Currency   string `json:"currency"`
	Allocation string `json:"allocation"`
	Balance    string `json:"balance"`
	Margin     string `json:"margin"`
	Available  string `json:"available"`
	Complete   bool   `json:"complete"`
}

const selectedPortfolio = `WITH selected AS (
 SELECT * FROM manager_portfolio WHERE ($1='' OR market=$1) AND ($2='' OR account_id=$2)
 AND ($3='' OR product=$3) AND ($4='' OR contract=$4) AND ($5='' OR stream=$5)
) `
const portfolioRows = selectedPortfolio + `
 SELECT s.stream,s.market,s.account_id,s.product,s.contract,s.currency,s.allocation::text,
 coalesce(d.day::text,''),coalesce(d.version::text,''),coalesce(d.statement->>'closingLots',''),
 coalesce(d.statement->>'balance',''),coalesce(d.statement->>'margin',''),coalesce(d.statement->>'available',''),
 CASE WHEN EXISTS(SELECT FROM manager_revision_jobs j WHERE j.market=s.stream AND j.state='frozen')
   OR EXISTS(SELECT FROM manager_market_runs r WHERE r.market=s.stream AND NOT r.superseded AND NOT r.closed
    AND EXISTS(SELECT FROM jsonb_each_text(r.data->'steps') step WHERE step.value='frozen')) THEN 'frozen'
 WHEN EXISTS(SELECT FROM manager_revision_jobs j WHERE j.market=s.stream AND
  (j.state='running' OR j.state='queued' AND j.data->>'nonce'<>'')) THEN 'verifying'
 WHEN d.published THEN 'published' WHEN d.day IS NOT NULL THEN 'prepared'
 WHEN EXISTS(SELECT FROM manager_market_versions v WHERE v.market=s.stream AND state='pending') THEN 'pending'
 WHEN EXISTS(SELECT FROM manager_market_versions v WHERE v.market=s.stream AND state='active' AND enabled) THEN 'active'
 ELSE 'registered' END,
 (SELECT jsonb_build_object('count',count(*),'limit',$8::int,'oldest',coalesce(min(r.day)::text,''))
 FROM manager_market_runs r WHERE r.market=s.stream AND NOT r.superseded AND NOT r.closed
 AND r.data#>>'{steps,cutoff}'='done' AND r.data#>>'{steps,publish}' IS DISTINCT FROM 'done')
 FROM (SELECT * FROM selected ORDER BY market,product,contract,account_id LIMIT 20 OFFSET $7) s
 LEFT JOIN LATERAL (SELECT day,version,statement,published FROM manager_effective_days e WHERE e.market=s.stream
   AND (nullif($6::text,'') IS NULL AND e.published OR e.day=nullif($6::text,'')::date)
   ORDER BY day DESC LIMIT 1) d ON true ORDER BY s.market,s.product,s.contract,s.account_id`

// Filter before aggregating and never sum pages, dates, or currencies.
// A missing confirmation invalidates the selected subtotal rather than
// contributing an invented zero or another date's closing.
const portfolioTotals = selectedPortfolio + `, by_currency AS (
 SELECT s.account_id,s.currency,sum(s.allocation) allocation,
 bool_and(coalesce(d.published,false) AND d.statement ?& ARRAY['balance','margin','available']
 AND NOT EXISTS(SELECT FROM manager_revision_jobs j WHERE j.market=s.stream
  AND (j.state IN ('running','frozen') OR j.state='queued' AND j.data->>'nonce'<>'')
  AND d.day BETWEEN (j.data->>'day')::date AND (j.data->>'through')::date)) complete,
 sum((d.statement->>'balance')::numeric) balance, sum((d.statement->>'margin')::numeric) margin,
 sum((d.statement->>'available')::numeric) available
 FROM selected s LEFT JOIN manager_effective_days d ON s.stream=d.market AND d.day=$6::date
 GROUP BY s.account_id,s.currency
) SELECT account_id,currency,allocation::text,
 CASE WHEN complete THEN balance::text ELSE '' END,
 CASE WHEN complete THEN margin::text ELSE '' END,
 CASE WHEN complete THEN available::text ELSE '' END, complete
 FROM by_currency ORDER BY account_id,currency`

func (s scheduleService) portfolio(c *gin.Context) {
	day, account, stream := c.Query("day"), c.Query("account"), c.Query("stream")
	market, product, contract := c.Query("market"), c.Query("product"), c.Query("contract")
	page, err := strconv.Atoi(c.DefaultQuery("page", "1"))
	code := func(v string) bool { return v == "" || opsCode.MatchString(v) }
	if err != nil || page < 1 || page > 100000000 || !code(market) || !code(contract) || !code(product) ||
		day != "" && !opsDate(day) || stream != "" && !streamPattern.MatchString(stream) || account != "" && !idPattern.MatchString(account) {
		fail(c, 400, "请核对账簿筛选条件、结算日和页码")
		return
	}
	ctx := c.Request.Context()
	var total int
	var items []portfolioRow
	totals := []portfolioTotal{}
	err = pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		args := []any{market, account, product, contract, stream}
		if e := tx.QueryRow(ctx, selectedPortfolio+"SELECT count(*) FROM selected", args...).Scan(&total); e != nil {
			return e
		}
		args = append(args, day)
		rows, e := tx.Query(ctx, portfolioRows, append(args, (page-1)*20, pendingMarketDays)...)
		if e != nil {
			return e
		}
		items, e = pgx.CollectRows(rows, pgx.RowToStructByPos[portfolioRow])
		if e != nil || day == "" {
			return e
		}
		rows, e = tx.Query(ctx, portfolioTotals, args...)
		if e != nil {
			return e
		}
		totals, e = pgx.CollectRows(rows, pgx.RowToStructByPos[portfolioTotal])
		return e
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, gin.H{"items": items, "total": total, "totals": totals})
}
