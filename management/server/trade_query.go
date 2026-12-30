package main

import (
	"fmt"
	"net/url"
	"slices"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

var tradeStatusChoices = map[string]string{
	"orders":         "filled canceled rejected pending abnormal",
	"fills":          "effective corrected reversed",
	"positions":      "",
	"details":        "effective corrected",
	"cancels":        "canceled",
	"changes":        "corrected reversed",
	"events":         "submitted accepted fill canceled rejected pending abnormal corrected reversed",
	"reconciliation": "matched missing extra difference",
}

func registerTrading(r *gin.RouterGroup, db *pgxpool.Pool) {
	r.GET("/trading/:kind", require("accounts.read"), require("trades.read"), func(c *gin.Context) { listTrading(c, db) })
}

type tradeFilter struct {
	kind, source, day string
	args              []any
	conditions        []string
}

func parseTradeFilter(p principal, kind string, q url.Values) (tradeFilter, bool) {
	f := tradeFilter{kind: kind, source: "simulation", day: tradeDay}
	for k, values := range q {
		if len(values) != 1 || !validText(values[0], 80) {
			return f, false
		}
		switch k {
		case "source":
			f.source = values[0]
		case "day":
			f.day = values[0]
		case "account", "group", "market", "product", "contract", "strategy", "order", "fill", "venue", "status", "side", "q", "from", "to", "page", "size":
		default:
			return f, false
		}
	}
	if p.DataProfile == "runtime" && f.source != "platform" || f.source != "simulation" && f.source != "platform" || !opsDate(f.day) ||
		q.Has("account") && !idPattern.MatchString(q.Get("account")) ||
		q.Has("group") && !validGroup(q.Get("group")) ||
		q.Has("status") && !slices.Contains(strings.Fields(tradeStatusChoices[kind]), q.Get("status")) ||
		q.Has("venue") && !slices.Contains([]string{"internal", "external", "platform"}, q.Get("venue")) {
		return f, false
	}
	f.args = append(p.scopeArgs(), f.source, f.day, q.Get("account"), q.Get("group"))
	add := func(clause string, v any) {
		f.args = append(f.args, v)
		f.conditions = append(f.conditions, fmt.Sprintf(clause, len(f.args)))
	}
	for _, key := range []string{"market", "product", "contract", "strategy", "venue", "status", "side", "order", "fill"} {
		v := q.Get(key)
		if v == "" {
			continue
		}
		col := key
		if key == "side" {
			if kind == "positions" {
				if v == "多" {
					v = "买开"
				} else if v == "空" {
					v = "卖开"
				}
			}
			if v != "买开" && v != "卖开" {
				return f, false
			}
		}
		if key == "order" || key == "fill" {
			col += "_id"
		}
		if key == "fill" && kind == "orders" {
			add(`EXISTS(SELECT FROM manager_trade_fill_facts fact WHERE
              (fact.source,fact.day,fact.account_id,fact.order_id)=(x.source,x.day,x.account_id,x.order_id) AND fact.fill_id=$%d)`, v)
		} else {
			add("x."+col+"=$%d", v)
		}
	}
	if q.Has("q") {
		add(`strpos(lower(concat_ws(' ',x.account_id,x.market,x.product,x.contract,x.strategy,x.order_id,x.fill_id,x.reason)),lower($%d))>0`, q.Get("q"))
	}
	var start time.Time
	for _, key := range []string{"from", "to"} {
		if !q.Has(key) {
			continue
		}
		at, err := time.Parse(time.RFC3339Nano, q.Get(key))
		if err != nil || at.Year() < 1 {
			return f, false
		}
		if key == "from" {
			start = at
			add("x.at>=$%d", at)
		} else {
			if at.Before(start) {
				return f, false
			}
			add("x.at<=$%d", at)
		}
	}
	return f, true
}

const commonTradeCols = `source,day,account_id,cutoff,at,market,product,contract,strategy,venue,side,order_id,`
const emptyTradeRaw = `NULL::bigint AS raw_quantity,NULL::numeric AS raw_price`
const emptyTradeOrder = `NULL::bigint AS filled,NULL::bigint AS canceled`
const emptyTradeCounter = `NULL::bigint AS counter_quantity,NULL::numeric AS counter_price`

func tradeInputSQL(kind string) string {
	switch kind {
	case "orders":
		return "SELECT " + commonTradeCols + `''::text AS fill_id,status,reason,quantity,price,filled,canceled,` +
			emptyTradeRaw + "," + emptyTradeCounter + " FROM manager_trade_orders"
	case "details", "positions", "fills":
		sql := "SELECT " + commonTradeCols + `fill_id,status,reason,quantity,price,` + emptyTradeOrder +
			",raw_quantity,raw_price," + emptyTradeCounter + " FROM manager_trade_fills"
		if kind != "fills" {
			sql += " WHERE quantity>0"
		}
		return sql
	case "reconciliation":
		return "SELECT " + commonTradeCols + `fill_id,status,reason,quantity,price,` + emptyTradeOrder + "," +
			emptyTradeRaw + ",counter_quantity,counter_price FROM manager_trade_reconciliation"
	default:
		sql := `SELECT e.source,e.day,e.account_id,e.cutoff,e.at,o.market,o.product,o.contract,o.strategy,o.venue,o.side,
            e.order_id,e.fill_id,e.event AS status,e.reason,e.quantity,e.price,` + emptyTradeOrder +
			`,f.quantity AS raw_quantity,f.price AS raw_price,` + emptyTradeCounter + `
            FROM manager_trade_events e JOIN manager_trade_order_facts o USING(source,day,account_id,order_id)
            LEFT JOIN manager_trade_fill_facts f USING(source,day,account_id,order_id,fill_id)`
		if kind == "cancels" {
			sql += " WHERE e.event='canceled'"
		}
		if kind == "changes" {
			sql += " WHERE e.event IN ('corrected','reversed')"
		}
		return sql
	}
}

// Position filters apply to the opening fills before aggregation. Selecting
// one strategy or order never returns the rest of that contract's holdings.
func (f tradeFilter) query() string {
	sql := `WITH visible AS(
       SELECT c.account_id,c.cutoff,c.as_of,c.complete FROM manager_trade_cuts c JOIN manager_accounts a ON a.id=c.account_id
       WHERE ` + accountScopeSQL + ` AND c.source=$4 AND c.day=$5 AND ($6::text='' OR a.id=$6) AND ($7::text='' OR a.group_name=$7)
    ), chosen AS (
       SELECT x.* FROM (` + tradeInputSQL(f.kind) + `) x JOIN visible v ON v.account_id=x.account_id
       WHERE x.source=$4 AND x.day=$5`
	for _, c := range f.conditions {
		sql += " AND " + c
	}
	sql += "), result AS ("
	if f.kind == "positions" {
		sql += `SELECT source,day,account_id,cutoff,max(at) AS at,market,product,contract,
          '' AS strategy,'' AS venue,CASE side WHEN '买开' THEN '多' ELSE '空' END AS side,
          '' AS order_id,'' AS fill_id,'' AS status,'' AS reason,sum(quantity)::bigint AS quantity,NULL::numeric AS price,` +
			emptyTradeOrder + "," + emptyTradeRaw + "," + emptyTradeCounter + `,
          round(sum(price*quantity)/sum(quantity),8) AS avg_price FROM chosen
          GROUP BY source,day,account_id,cutoff,market,product,contract,side`
	} else {
		sql += "SELECT *,NULL::numeric AS avg_price FROM chosen"
	}
	return sql + ") "
}

type tradingRow struct {
	Account         string `json:"account"`
	Day             string `json:"day"`
	Cutoff          string `json:"cutoff"`
	At              string `json:"at"`
	Market          string `json:"market"`
	Product         string `json:"product"`
	Contract        string `json:"contract"`
	Strategy        string `json:"strategy"`
	Venue           string `json:"venue"`
	Side            string `json:"side"`
	OrderID         string `json:"orderId"`
	FillID          string `json:"fillId"`
	Status          string `json:"status"`
	Reason          string `json:"reason"`
	Quantity        string `json:"quantity"`
	Price           string `json:"price"`
	Filled          string `json:"filled"`
	Canceled        string `json:"canceled"`
	RawQuantity     string `json:"rawQuantity"`
	RawPrice        string `json:"rawPrice"`
	CounterQuantity string `json:"counterQuantity"`
	CounterPrice    string `json:"counterPrice"`
	AvgPrice        string `json:"avgPrice"`
}
type tradingSummary struct {
	Quantity    string `json:"quantity"`
	Filled      string `json:"filled"`
	Canceled    string `json:"canceled"`
	Pending     int    `json:"pending"`
	Abnormal    int    `json:"abnormal"`
	Differences int    `json:"differences"`
}

const tradeTotals = `SELECT count(*),coalesce(sum(quantity)::text,''),coalesce(sum(filled)::text,''),coalesce(sum(canceled)::text,''),
    count(*) FILTER(WHERE status='pending'),count(*) FILTER(WHERE status='abnormal'),
    count(*) FILTER(WHERE status IN ('missing','extra','difference')),
    (SELECT CASE WHEN min(as_of)=max(as_of) THEN to_char(max(as_of) AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"') ELSE '' END FROM visible),
    (SELECT CASE WHEN min(cutoff)=max(cutoff) THEN min(cutoff)::text ELSE '' END FROM visible),
    (SELECT coalesce(bool_and(complete),false) FROM visible) FROM result`
const tradeRows = `SELECT account_id,to_char(day,'YYYY-MM-DD'),cutoff::text,
    to_char(at AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"'),market,product,contract,strategy,venue,side,order_id,fill_id,status,reason,
    coalesce(quantity::text,''),coalesce(price::text,''),coalesce(filled::text,''),coalesce(canceled::text,''),
    coalesce(raw_quantity::text,''),coalesce(raw_price::text,''),coalesce(counter_quantity::text,''),coalesce(counter_price::text,''),
    coalesce(trim_scale(avg_price)::text,'') FROM result `

func listTrading(c *gin.Context, db *pgxpool.Pool) {
	kind := c.Param("kind")
	if _, ok := tradeStatusChoices[kind]; !ok {
		fail(c, 404, "未找到交易查询类别")
		return
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	q, err := url.ParseQuery(c.Request.URL.RawQuery)
	if err == nil && q.Get("source") == "run" {
		listNativeTrades(c, db, kind, q, size, offset)
		return
	}
	f, valid := parseTradeFilter(actor(c), kind, q)
	if err != nil || !valid {
		fail(c, 400, "请核对数据来源、业务日期、筛选条件及时间范围")
		return
	}
	sql := f.query()
	var total int
	var asOf, cutoff string
	var complete bool
	var summary tradingSummary
	var items []tradingRow
	ctx := c.Request.Context()
	err = pgx.BeginTxFunc(ctx, db, pgx.TxOptions{AccessMode: pgx.ReadOnly, IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		if err := tx.QueryRow(ctx, sql+tradeTotals, f.args...).Scan(&total, &summary.Quantity, &summary.Filled, &summary.Canceled,
			&summary.Pending, &summary.Abnormal, &summary.Differences, &asOf, &cutoff, &complete); err != nil {
			return err
		}
		order := "ORDER BY at DESC,account_id,order_id,fill_id,contract,side,status"
		if kind == "events" {
			order = "ORDER BY at,account_id,order_id,fill_id,status DESC"
		}
		rows, err := tx.Query(ctx, sql+tradeRows+order+fmt.Sprintf(" LIMIT %d OFFSET %d", size, offset), f.args...)
		if err != nil {
			return err
		}
		items, err = pgx.CollectRows(rows, pgx.RowToStructByPos[tradingRow])
		return err
	})
	if err != nil {
		internal(c, err)
		return
	}
	switch kind {
	case "events", "changes", "reconciliation":
		summary.Quantity = ""
	}
	c.JSON(200, gin.H{"source": f.source, "day": f.day, "items": items, "total": total, "page": 1 + offset/size, "size": size,
		"asOf": asOf, "cutoff": cutoff, "complete": complete, "summary": summary})
}
