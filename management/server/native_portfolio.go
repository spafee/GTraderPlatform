package main

import (
	"bytes"
	"encoding/csv"
	"errors"
	"slices"
	"strconv"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// Preserve the table's field names, but never expose a writable account
// configuration or fabricate a currency, permissions or percentage rates.
type portfolioProof struct {
	Internal     string  `json:"internal,omitempty"`
	ID           string  `json:"id"`
	Name         string  `json:"name"`
	Group        string  `json:"group"`
	Day          string  `json:"day"`
	Term         string  `json:"term"`
	Cut          string  `json:"cut"`
	Opening      string  `json:"opening"`
	Equity       string  `json:"equity"`
	Available    string  `json:"available"`
	Margin       string  `json:"margin"`
	FrozenMargin string  `json:"frozenMargin"`
	FrozenFee    string  `json:"frozenFee"`
	Fee          string  `json:"fee"`
	PnL          string  `json:"pnl"`
	Risk         *string `json:"risk"`
	Working      string  `json:"working"`
	Filled       string  `json:"filled"`
	MarginPerLot string  `json:"marginPerLot"`
	FeePerLot    string  `json:"feePerLot"`
}

// Filter after ranking so that a previous segment can never masquerade
// as an account's current balance. Order by the inspector's source line.
const portfolioCTE = `WITH proofs AS (
 SELECT account AS id,'交易账户 '||account AS name,'分区 '||(body->>'partition') AS group_name,
 day,body->>'term' AS term,body->>'cut' AS cut,line,body,
 (body->>'balance')::numeric AS equity, (body->>'used_margin')::numeric AS margin,
 (body->>'available')::numeric AS available, (body->>'fee')::numeric AS fee,
 (body->>'balance')::numeric-(body->>'opening')::numeric AS pnl
 FROM manager_v2_proofs WHERE run=$1 AND kind='funds' AND line>0
 AND ($2='' OR account=$2) AND ($3='' OR strpos('交易账户 '||account,$3)>0)
), latest AS (
 SELECT DISTINCT ON (id) * FROM proofs ORDER BY id,line DESC
), selected AS (
 SELECT * FROM latest WHERE ($4='' OR group_name=$4) AND (NOT $5::boolean OR ` + alertCondition + `)
) `

const nativePortfolioRows = `SELECT coalesce((SELECT a.name||' · '||a.id FROM manager_trade_links t JOIN manager_accounts a ON a.id=t.account_id WHERE t.run=$1 AND t.original=manager_accounts.id AND $8::boolean),''),id,name,group_name,day::text,term,cut,body->>'opening',
 equity::text,available::text,margin::text,body->>'frozen_margin',body->>'frozen_fees',
 fee::text,pnl::text,CASE WHEN equity>0 THEN trim_scale(round(margin*100/equity,20))::text END,
 body->>'working',body->>'filled',body->>'margin_rate',body->>'fee_rate' FROM selected AS manager_accounts`

const portfolioTrend = `SELECT day::text||' · 段'||term||' / '||cut,
 sum(equity)::text,sum(margin)::text,sum(available)::text,sum(pnl)::text
 FROM proofs WHERE id IN (SELECT id FROM selected) `

func (a accounts) nativePortfolio(c *gin.Context, f filter, export bool) {
	ctx := c.Request.Context()
	run, _, _ := runtimeSource()
	revision := run + "-" + strconv.FormatInt(runtimeCut.UnixMicro(), 10)
	size, offset := f.size, f.offset
	const capRows = 10000
	if export {
		if c.Query("revision") != revision {
			fail(c, 409, "核账截止已变更，请刷新后重新导出")
			return
		}
		size, offset = capRows+1, 0
	}
	args := []any{run, f.ID, f.Query, f.Group, f.Alert}
	var items []portfolioProof
	var total, alerts, segments int
	var s summary
	groups := []grouped{}
	trend := []snapshot{}
	err := pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var ready bool
		if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_v2_checks WHERE run=$1 AND captured_at=$2 AND NOT frozen AND confirmed=segments)`, run, runtimeCut).Scan(&ready); err != nil {
			return err
		}
		if !ready {
			return errVersion
		}
		rows, err := tx.Query(ctx, portfolioCTE+nativePortfolioRows+f.order+" LIMIT $6 OFFSET $7", append(args, size, offset, actor(c).Role == "admin" && !export)...)
		if err != nil {
			return err
		}
		items, err = pgx.CollectRows(rows, pgx.RowToStructByPos[portfolioProof])
		if err != nil || export {
			return err
		}
		err = tx.QueryRow(ctx, portfolioCTE+`SELECT count(*),count(*) FILTER(WHERE `+alertCondition+`),
    count(DISTINCT (day,term,cut)) FROM selected`, args...).Scan(&total, &alerts, &segments)
		if err != nil || total == 0 {
			return err
		}
		// Suppress totals entirely if the selected latest rows span different cuts.
		if segments == 1 {
			err = tx.QueryRow(ctx, portfolioCTE+`SELECT sum(equity)::text,sum(margin)::text,sum(available)::text,sum(pnl)::text,
    sum(fee)::text,CASE WHEN sum(equity)>0 THEN trim_scale(round(sum(margin)*100/sum(equity),20))::text END FROM selected`, args...).Scan(&s.Equity, &s.Margin, &s.Available, &s.PnL, &s.Fee, &s.Risk)
			if err != nil {
				return err
			}
			if f.days > 0 {
				rows, err = tx.Query(ctx, portfolioCTE+"SELECT group_name,sum(equity)::text,count(*) FROM selected GROUP BY group_name ORDER BY group_name", args...)
				if err != nil {
					return err
				}
				groups, err = pgx.CollectRows(rows, pgx.RowToStructByPos[grouped])
				if err != nil {
					return err
				}
			}
		}
		if f.days == 0 {
			return nil
		}
		rows, err = tx.Query(ctx, portfolioCTE+portfolioTrend+" GROUP BY day,term,cut ORDER BY max(line) DESC LIMIT $6", append(args, f.days)...)
		if err != nil {
			return err
		}
		trend, err = pgx.CollectRows(rows, pgx.RowToStructByPos[snapshot])
		return err
	})
	if errors.Is(err, errVersion) {
		fail(c, 409, "核账截止已变化或冻结")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	if export {
		if len(items) > capRows {
			fail(c, 400, "单次导出不能超过 10000 条，请缩小筛选范围")
			return
		}
		a.exportPortfolio(c, items, f, revision)
		return
	}
	slices.Reverse(trend)
	c.JSON(200, gin.H{"items": items, "revision": revision, "run": run, "total": total, "alertCount": alerts, "summary": s, "mixedCuts": segments > 1,
		"groups": groups, "trend": trend, "tradingDay": runtimeDay, "asOf": runtimeCut})
}

func (a accounts) exportPortfolio(c *gin.Context, items []portfolioProof, f filter, revision string) {
	var out bytes.Buffer
	out.WriteString("\uFEFF")
	w := csv.NewWriter(&out)
	w.UseCRLF = true
	w.Write([]string{"交易日", "交易段", "截止", "交易编号", "分区", "金额单位", "期初余额", "余额", "余额变动", "可用", "已用保证金", "冻结保证金", "手续费", "冻结手续费", "保证金占比(%)", "在途手数", "成交手数"})
	for _, r := range items {
		risk := ""
		if r.Risk != nil {
			risk = *r.Risk
		}
		w.Write([]string{r.Day, r.Term, r.Cut, r.ID, r.Group, "原始最小单位", r.Opening, r.Equity, r.PnL, r.Available, r.Margin, r.FrozenMargin, r.Fee, r.FrozenFee, risk, r.Working, r.Filled})
	}
	w.Flush()
	if err := w.Error(); err != nil {
		internal(c, err)
		return
	}
	if err := record(c.Request.Context(), a.db, c.GetString("username"), "导出明细", "交易编号资金", "", gin.H{"revision": revision, "filter": f, "count": len(items)}); err != nil {
		internal(c, err)
		return
	}
	c.Header("Content-Disposition", "attachment; filename=run-accounts-"+runtimeDay+".csv")
	c.Data(200, "text/csv; charset=utf-8", out.Bytes())
}
