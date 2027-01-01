package main

import (
	"bytes"
	"context"
	"encoding/csv"
	"github.com/jackc/pgx/v5"
	"strconv"

	"github.com/gin-gonic/gin"
	"gtrader/manager/internal/marketwire"
)

// A single SQL statement fixes the original receipt, every correction
// and any unresolved delivery at the same PostgreSQL snapshot.
const versionReportSQL = `WITH base AS (
 SELECT p.market physical,p.account_id,p.contract,p.currency,d.run,d.version,d.published,
 t.basis->'Current' card,d.original->'statement' statement,i.response original,
 c.run IS NOT NULL posted,coalesce(pub.response,'{}'::jsonb) publication,
 EXISTS(SELECT FROM manager_revision_jobs j WHERE j.market=p.stream
 AND (j.state IN ('running','frozen') OR j.state='queued' AND j.data->>'nonce'<>'')) OR
 EXISTS(SELECT FROM manager_market_runs mr WHERE mr.market=p.stream AND NOT mr.superseded AND NOT mr.closed
 AND EXISTS(SELECT FROM jsonb_each_text(mr.data->'steps') z WHERE value='frozen')) unresolved
 FROM manager_portfolio p JOIN manager_effective_days d ON d.market=p.stream
 JOIN manager_daily_terms t ON t.run=d.run
 JOIN manager_market_intents i ON i.run=d.run AND i.step='settle' AND i.response->>'Nonce'=i.nonce::text
 LEFT JOIN manager_daily_closings c ON c.run=d.run
 LEFT JOIN manager_market_intents pub ON pub.nonce=c.receipt AND pub.run=d.run AND pub.step='publish' AND pub.response->>'Nonce'=pub.nonce::text
 WHERE p.stream=$1 AND d.day=$2::date
), versions AS (
 SELECT run,1::bigint v,card,statement,original->>'Evidence' evidence,'' job,posted,publication receipt FROM base
 UNION ALL SELECT e.run,e.version,e.card,e.statement,e.evidence,e.job::text,true,h.response
 FROM base b JOIN manager_revision_entries e ON e.run=b.run JOIN manager_revision_receipts h ON h.job=e.job AND h.market=$1
 JOIN manager_revision_intents cmd ON cmd.job=h.job AND cmd.nonce=h.nonce AND h.response @> cmd.command
)
SELECT physical,account_id,contract,currency,b.run::text,b.version,b.published,b.unresolved,b.original,
 v.v,v.card,v.statement,v.evidence,v.job,v.posted,v.receipt FROM versions v JOIN base b USING(run)
 ORDER BY v.v LIMIT 2001`

type historyLine struct {
	Version string          `json:"version"`
	Job     string          `json:"job"`
	Posted  bool            `json:"posted"`
	At      string          `json:"at"`
	Mark    string          `json:"mark"`
	Rate    string          `json:"rate"`
	Bill    dailyStatement  `json:"bill"`
	Delta   *dailyStatement `json:"delta,omitempty"`
}
type ledgerHistory struct {
	original marketwire.Receipt
	verified dailyCard     // Internal only. The API and snapshot retain their existing shape.
	Stream   string        `json:"stream"`
	Market   string        `json:"market"`
	Account  string        `json:"account"`
	Contract string        `json:"contract"`
	Currency string        `json:"currency"`
	Day      string        `json:"day"`
	Run      string        `json:"run"`
	Items    []historyLine `json:"items"`
	Snapshot string        `json:"snapshot"`
}

func (s scheduleService) versionReport(c *gin.Context) {
	ctx := c.Request.Context()
	r := ledgerHistory{Stream: c.Query("stream"), Day: c.Query("day")}
	export := c.Query("export") == "1"
	p := actor(c)
	if export && (!p.Can("report.export") || !p.Can("funds.export") || !p.Can("settlement.export") || !p.Can("accounts.export")) {
		fail(c, 403, "缺少报表、账户、资金或结算导出权限")
		return
	}
	if !streamPattern.MatchString(r.Stream) || !opsDate(r.Day) {
		fail(c, 400, "请指定组合账簿和结算日")
		return
	}
	if err := verifiedHistory(ctx, s.db, &r); err != nil {
		rollFail(c, err)
		return
	}
	if !export {
		c.JSON(200, r)
		return
	}
	if c.Query("snapshot") != r.Snapshot {
		fail(c, 409, "版本已变化，请重新核对后导出")
		return
	}
	var b bytes.Buffer
	b.WriteString("\xef\xbb\xbf")
	w := csv.NewWriter(&b)
	_ = w.Write([]string{"账簿", "交易日", "市场", "账户", "合约", "币种", "批次", "版本", "更正申请", "上场时间 UTC", "结算价", "费率版本", "结存手数", "持仓盈亏", "平仓盈亏", "手续费", "保证金", "余额", "可用", "持仓变动", "手续费变动", "保证金变动", "余额变动", "可用变动"})
	for _, l := range r.Items {
		d := dailyStatement{}
		if l.Delta != nil {
			d = *l.Delta
		}
		x := l.Bill
		_ = w.Write([]string{r.Stream, r.Day, csvName(r.Market), csvName(r.Account), csvName(r.Contract), r.Currency, r.Run, l.Version, l.Job, l.At, l.Mark, l.Rate, x.ClosingLots, x.HoldingPnL, x.ClosePnL, x.Fee, x.Margin, x.Balance, x.Available, d.ClosingLots, d.Fee, d.Margin, d.Balance, d.Available})
	}
	w.Flush()
	if err := record(ctx, s.db, p.Username, "导出结算版本", r.Stream, r.Day, map[string]string{"snapshot": r.Snapshot, "run": r.Run}); err != nil {
		internal(c, err)
		return
	}
	c.Header("Content-Disposition", "attachment; filename=ledger-versions.csv")
	c.Data(200, "text/csv; charset=utf-8", b.Bytes())
}

// The per-stream report and family totals must enforce the same receipt checks.
func verifiedHistory(ctx context.Context, q interface {
	Query(context.Context, string, ...any) (pgx.Rows, error)
}, r *ledgerHistory) error {
	rows, err := q.Query(ctx, versionReportSQL, r.Stream, r.Day)
	if err != nil {
		return err
	}
	defer rows.Close()
	var latest int64
	for rows.Next() {
		var orig, receipt marketwire.Receipt
		var v int64
		var published, unresolved bool
		var line historyLine
		var card dailyCard
		var evidence string
		if err = rows.Scan(&r.Market, &r.Account, &r.Contract, &r.Currency, &r.Run, &latest, &published, &unresolved, &orig, &v, &card, &line.Bill, &evidence, &line.Job, &line.Posted, &receipt); err != nil {
			return err
		}
		if unresolved || !published {
			return rollIssue{409, "上场尚未核实，暂不生成报表"}
		}
		if latest > 2000 {
			return rollIssue{413, "版本数超过单次核验上限"}
		}
		rec := marketwire.Receipt{Key: marketwire.Key{Current: card.Terms}, Generation: orig.Generation, Evidence: evidence}
		bill, ok := rec.Settlement()
		if v != int64(len(r.Items)+1) || !ok || !intactRevisionCard(card) || card.View.Day != r.Day || card.View.Account != r.Account ||
			card.View.Currency != r.Currency || card.View.Contract != r.Contract || card.Snapshot.Market != r.Market ||
			orig.Action != "settle" || orig.Day != r.Day || orig.Market != r.Stream || !orig.Confirms(orig.Key) || verifyRevisionFills(orig, bill) != nil ||
			(v == 1 && card.Terms != orig.Current) {
			return rollIssue{409, "原始成交或结算版本不匹配"}
		}
		checked, e := reconcileDaily(card, bill)
		if e != nil || checked != line.Bill {
			return rollIssue{409, "逐版复算未通过"}
		}
		if line.Posted {
			if !receipt.Confirms(receipt.Key) || receipt.Market != r.Stream ||
				(v == 1 && (receipt.Action != "publish" || receipt.Day != r.Day || receipt.Evidence != evidence)) ||
				(v > 1 && receipt.Action != "revise") {
				return rollIssue{409, "缺少对应上场回执"}
			}
			line.At = receipt.At.UTC().Format("2006-01-02T15:04:05.000Z")
		}
		line.Version, line.Mark, line.Rate = strconv.FormatInt(v, 10), card.View.Mark, card.View.Version
		if v > 1 {
			d := revisionDelta(r.Items[len(r.Items)-1].Bill, line.Bill, int(card.Terms.Digits))
			line.Delta = &d
		}
		r.Items = append(r.Items, line)
		r.verified, r.original = card, orig
	}
	if err = rows.Err(); err != nil {
		return err
	}
	if len(r.Items) == 0 {
		return rollIssue{404, "尚无可核验结算记录"}
	}
	if latest != int64(len(r.Items)) || !r.Items[len(r.Items)-1].Posted {
		return rollIssue{409, "结算历史不完整"}
	}
	r.Snapshot, err = fundDigest(*r)
	if err != nil {
		return err
	}
	return nil
}
