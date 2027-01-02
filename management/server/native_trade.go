package main

import (
	"context"
	"fmt"
	"net/url"
	"regexp"
	"slices"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

var tradeRunID = regexp.MustCompile(`^[0-9]{1,20}$`)

// The checked segment is the accounting boundary. Filter by execution, order
// or side only after calculating the complete segment's FIFO remainder.
const tradeProofs = `WITH facts AS (
 SELECT line,account AS account_id,kind,comparison,body b,body->>'term' term,
 body->>'generation' generation, body->>'cut' cutoff, body->>'venue' market,
 body->>'instrument' contract, body->>'order' order_id,body->>'execution' fill_id,
 body->>'session' session_id, (body->>'lots')::numeric lots,
 CASE body->>'side' WHEN 'buy' THEN '买' WHEN 'sell' THEN '卖' END side
 FROM manager_v2_proofs WHERE run=$1 AND day=$2 AND ($3='' OR account=$3)
 AND ($4='' OR body->>'term'=$4) AND (line>0 OR comparison='extra')
), projected AS (`

const tradeSegmentKey = `account_id,term,generation,cutoff,market,contract`

func tradeProofProjection(kind string) string {
	switch kind {
	case "orders":
		return `SELECT o.*,s.price,s.quantity,f.filled,(o.b->>'cancelled')::numeric canceled,
  CASE WHEN (o.b->>'reserved')::numeric>0 THEN 'pending'
   WHEN (o.b->>'rejected')::numeric>0 THEN 'rejected'
   WHEN (o.b->>'cancelled')::numeric>0 THEN 'canceled'
   WHEN (o.b->>'withdrawn')::numeric>0 THEN 'withdrawn'
   WHEN f.filled=s.quantity THEN 'filled' ELSE 'abnormal' END status,
  f.direction AS direction,s.session_id AS session
  FROM facts o LEFT JOIN (
   SELECT ` + tradeSegmentKey + `,order_id,max(session_id) session_id,max((b->>'order_lots')::numeric) quantity,
   max((b->>'limit_ticks')::numeric) price FROM facts WHERE kind='submit' AND line>0
   GROUP BY ` + tradeSegmentKey + `,order_id HAVING count(*)=1
  ) s USING (` + tradeSegmentKey + `,order_id)
  LEFT JOIN (
   SELECT ` + tradeSegmentKey + `,order_id,sum(lots) filled,CASE WHEN count(side)=count(*) AND min(side)=max(side) THEN min(side) END direction
   FROM facts WHERE kind='effective' AND line>0 GROUP BY ` + tradeSegmentKey + `,order_id
  ) f USING (` + tradeSegmentKey + `,order_id) WHERE o.kind='order' AND o.line>0`
	case "positions":
		return `SELECT *,abs(lots) quantity,CASE WHEN lots>0 THEN '多' WHEN lots<0 THEN '空' ELSE '平' END direction,
  CASE WHEN comparison='matched' THEN round((b->>'signed_basis')::numeric/nullif(lots,0),8) END avg_price,
  comparison status FROM facts WHERE kind='fifo' AND line>0`
	case "details":
		// Under FIFO, open lots are the newest same-side fills up to abs(net).
		return `SELECT *,least(lots,remaining) quantity,(b->>'ticks')::numeric price,
  CASE WHEN b?'correction' THEN 'corrected' ELSE 'effective' END status FROM (
    SELECT f.*,abs(p.lots)-coalesce(sum(f.lots) OVER (PARTITION BY ` + tradeSegmentKey + `
      ORDER BY f.line DESC ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING),0) remaining
    FROM facts f JOIN facts p USING (` + tradeSegmentKey + `)
    WHERE f.kind='effective' AND f.line>0 AND p.kind='fifo' AND p.comparison='matched'
    AND f.lots>0 AND ((p.lots>0 AND f.side='买') OR (p.lots<0 AND f.side='卖'))
  ) layers WHERE remaining>0`
	case "fills", "changes":
		sql := `SELECT *,lots quantity,(b->>'ticks')::numeric price,
  (b->>'original')::numeric raw_quantity,(b->>'original_ticks')::numeric raw_price,
  CASE WHEN lots=0 THEN 'reversed' WHEN b?'correction' THEN 'corrected' ELSE 'effective' END status
  FROM facts WHERE kind='effective' AND line>0`
		if kind == "changes" {
			sql += " AND b?'correction'"
		}
		return sql
	case "reconciliation":
		return `SELECT *,lots quantity,(b->>'ticks')::numeric price,comparison status FROM facts WHERE kind='fill'`
	case "cancels":
		return `SELECT *,lots quantity,'canceled' status FROM facts WHERE kind='cancelled' AND line>0`
	default:
		return `SELECT *,lots quantity,CASE WHEN kind='submit' THEN (b->>'limit_ticks')::numeric ELSE (b->>'ticks')::numeric END price,
  CASE kind WHEN 'submit' THEN 'submitted' WHEN 'cancelled' THEN 'canceled'
  WHEN 'effective' THEN CASE WHEN lots=0 THEN 'reversed' ELSE 'corrected' END ELSE kind END status
  FROM facts WHERE line>0 AND (kind IN ('submit','accepted','fill','cancel_request','cancelled','rejected')
  OR (kind='effective' AND b?'correction'))`
	}
}

type nativeTradeRow struct {
	tradingRow
	Term       string           `json:"term"`
	Session    string           `json:"session"`
	Event      string           `json:"event"`
	Sequence   string           `json:"sequence"`
	Generation string           `json:"generation"`
	Correction string           `json:"correction"`
	Prior      string           `json:"prior"`
	Revision   string           `json:"revision"`
	Trail      []nativeFillStep `json:"trail,omitempty" db:"-"`
	TrailGap   bool             `json:"trailGap,omitempty" db:"-"`
}

func nativeTradeQuery(kind, run string, q url.Values) (string, []any, bool) {
	day := q.Get("day")
	if !q.Has("day") {
		day = runtimeDay
	}
	if !opsDate(day) {
		return "", nil, false
	}
	args := []any{run, day, q.Get("account"), q.Get("term")}
	sql := tradeProofs + tradeProofProjection(kind) + `), result AS (
 SELECT p.*,to_jsonb(p)-'b' AS valueset FROM projected p WHERE true`
	for key, values := range q {
		if len(values) != 1 || !validText(values[0], 80) {
			return "", nil, false
		}
		v := values[0]
		clause := ""
		switch key {
		case "size", "page", "day", "source":
			continue
		case "account", "term":
			if !tradeRunID.MatchString(v) {
				return "", nil, false
			}
			continue
		case "session", "correction", "generation", "cutoff":
			if !tradeRunID.MatchString(v) {
				return "", nil, false
			}
			switch key {
			case "session":
				if kind == "positions" {
					return "", nil, false
				}
				clause = "p.session_id=$%d"
				if kind == "orders" {
					clause = "p.session=$%d"
				}
			case "correction":
				if kind != "fills" && kind != "changes" {
					return "", nil, false
				}
				clause = "p.b->>'correction'=$%d"
			default:
				clause = "p." + key + "=$%d"
			}
		case "market", "contract", "status", "side", "order", "fill":
			col := key
			if key == "status" {
				choices := tradeStatusChoices[kind]
				switch kind {
				case "orders":
					choices += " withdrawn"
				case "events":
					choices = "submitted accepted fill canceled rejected corrected reversed cancel_request"
				case "reconciliation", "positions":
					choices = "matched missing mismatch duplicate extra unknown"
				}
				if !slices.Contains(strings.Fields(choices), v) {
					return "", nil, false
				}
			}
			if key == "side" {
				if kind == "positions" {
					if !slices.Contains([]string{"多", "空", "平"}, v) {
						return "", nil, false
					}
				} else if v != "买" && v != "卖" {
					return "", nil, false
				}
				if kind == "positions" || kind == "orders" {
					col = "direction"
				}
			}
			if key == "order" || key == "fill" {
				col += "_id"
			}
			clause = "p." + col + "=$%d"
			if key == "fill" && kind == "orders" {
				clause = `EXISTS (SELECT FROM facts e WHERE e.kind='effective' AND e.fill_id=$%d
      AND (e.account_id,e.term,e.generation,e.cutoff,e.order_id)=(p.account_id,p.term,p.generation,p.cutoff,p.order_id))`
			}
		case "q":
			clause = `strpos(concat_ws(' ',p.account_id,p.market,p.contract,p.order_id,p.fill_id,coalesce(to_jsonb(p)->>'session',p.session_id),p.b->>'correction',p.b->>'event'),$%d)>0`
		default:
			return "", nil, false
		}
		args = append(args, v)
		sql += " AND " + fmt.Sprintf(clause, len(args))
	}
	return sql + ") ", args, true
}

const nativeTradeRows = `SELECT account_id,to_char($2::date,'YYYY-MM-DD'),coalesce(cutoff,''),'',coalesce(market,''),'',coalesce(contract,''),'','',
 coalesce(valueset->>'direction',side,''),coalesce(order_id,''),coalesce(fill_id,''),status,'',
 coalesce(valueset->>'quantity',''),coalesce(valueset->>'price',''),coalesce(valueset->>'filled',''),coalesce(valueset->>'canceled',''),
 coalesce(valueset->>'raw_quantity',''),coalesce(valueset->>'raw_price',''),'','',coalesce(valueset->>'avg_price',''),
 coalesce(term,''),coalesce(valueset->>'session',session_id,''),coalesce(b->>'event',''),coalesce(b->>'source_sequence',''),
 coalesce(generation,''),coalesce(b->>'correction',''),coalesce(b->>'prior',''),coalesce(b->>'change_revision','')
 FROM result ORDER BY %s LIMIT %d OFFSET %d`

func listNativeTrades(c *gin.Context, db *pgxpool.Pool, kind string, q url.Values, size, offset int) {
	if !nativeReader(c) {
		fail(c, 403, "当前用户无权查看已核账交易")
		return
	}
	run, _, ok := runtimeSource()
	if !ok {
		fail(c, 503, "未配置交易运行")
		return
	}
	sql, args, valid := nativeTradeQuery(kind, run, q)
	if !valid {
		fail(c, 400, "请核对交易账户、交易段及筛选条件")
		return
	}
	ctx, cancel := context.WithTimeout(c.Request.Context(), 10*time.Second)
	defer cancel()
	tx, err := db.BeginTx(ctx, pgx.TxOptions{AccessMode: pgx.ReadOnly, IsoLevel: pgx.RepeatableRead})
	if err != nil {
		internal(c, err)
		return
	}
	defer tx.Rollback(ctx)
	var ready bool
	if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_v2_checks WHERE run=$1 AND captured_at=$2 AND NOT frozen AND confirmed=segments)`, run, runtimeCut).Scan(&ready); err != nil {
		internal(c, err)
		return
	}
	if !ready {
		fail(c, 409, "核账截止已变化，请重新核对")
		return
	}
	var total int
	var summary tradingSummary
	var cutoff string
	err = tx.QueryRow(ctx, sql+`SELECT count(*),
  coalesce(CASE WHEN count(DISTINCT (term,generation,cutoff))=1 AND count(quantity)=count(*) THEN sum(quantity)::text END,''),
  coalesce(CASE WHEN count(DISTINCT (term,generation,cutoff))=1 AND count(valueset->>'filled')=count(*) THEN sum((valueset->>'filled')::numeric)::text END,''),
  coalesce(CASE WHEN count(DISTINCT (term,generation,cutoff))=1 AND count(valueset->>'canceled')=count(*) THEN sum((valueset->>'canceled')::numeric)::text END,''),
  count(*) FILTER(WHERE status='pending'),count(*) FILTER(WHERE status='abnormal'),count(*) FILTER(WHERE status<>'matched'),
  CASE WHEN count(DISTINCT (term,generation,cutoff))=1 AND min(cutoff)=max(cutoff) THEN min(cutoff) ELSE '' END FROM result`, args...).Scan(&total, &summary.Quantity, &summary.Filled, &summary.Canceled, &summary.Pending, &summary.Abnormal, &summary.Differences, &cutoff)
	if err != nil {
		internal(c, err)
		return
	}
	if kind == "events" || kind == "changes" || kind == "reconciliation" {
		summary.Quantity = ""
	}
	if kind != "reconciliation" {
		summary.Differences = 0
	}
	order := "line"
	if kind == "events" {
		// Inspector emits effective rows before the original sequence. Corrections
		// are final outcomes, not timestamps; display them after original events.
		order = "CASE WHEN kind='effective' THEN 1 ELSE 0 END,line"
	}
	rows, err := tx.Query(ctx, sql+fmt.Sprintf(nativeTradeRows, order, size, offset), args...)
	if err != nil {
		internal(c, err)
		return
	}
	items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[nativeTradeRow])
	if err != nil {
		internal(c, err)
		return
	}
	if kind == "fills" || kind == "changes" {
		if err := loadNativeTrail(ctx, tx, run, items); err != nil {
			internal(c, err)
			return
		}
	}
	c.JSON(200, gin.H{"source": "run", "day": args[1], "items": items, "total": total, "page": 1 + offset/size, "size": size, "asOf": runtimeCut, "cutoff": cutoff, "complete": true, "summary": summary})
}
