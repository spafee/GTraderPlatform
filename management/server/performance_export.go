package main

import (
	"context"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
)

const performanceKind = "deskPerformance"

var performanceAxes = map[string]string{"trader": "交易员", "account": "交易账户", "counter": "柜台账户", "product": "品种", "contract": "合约"}

type performanceSource struct {
	Pin  string
	At   string
	Rows []deskPerformance
}

func (q reportQuery) performanceKind(p principal) (reportKind, error) {
	if p.Role != "admin" || !p.AllAccounts || p.RunAccount {
		return reportKind{}, errScope
	}
	if !opsDate(q.From) || q.From != q.To || q.Period != "day" || len(q.Groups) != 1 || performanceAxes[q.Groups[0]] == "" || len(q.Filters) != 2 || !idPattern.MatchString(q.Filters["master"]) || !opsCurrency.MatchString(q.Filters["currency"]) || q.Detail {
		return reportKind{}, reportError("成交业绩导出条件无效")
	}
	return reportKind{Key: performanceKind, Label: "交易员与柜台成交业绩"}, nil
}

// One bounded reader per service. Never acquire the order admission lock,
// copy live book pointers to the queue, or accept financial values from HTTP.
var performanceSlot = make(chan struct{}, 1)

func (d *traderDesk) exportPerformance(c *gin.Context) {
	var in struct{ Master, Currency, Day, Pin, Axis string }
	if !readBody(c, &in) {
		return
	}
	q := reportQuery{Kind: performanceKind, From: in.Day, To: in.Day, Period: "day", Groups: []string{in.Axis}, Filters: map[string]string{"master": in.Master, "currency": in.Currency}}
	if _, err := q.performanceKind(actor(c)); err != nil {
		reportFail(c, err)
		return
	}
	if in.Day != tradeDay || in.Pin == "" {
		fail(c, 400, "请核对交易日和风险快照")
		return
	}
	select {
	case performanceSlot <- struct{}{}:
		defer func() { <-performanceSlot }()
	default:
		fail(c, 429, "正在读取业绩，请稍后再试")
		return
	}
	s := d.published.Load()
	if s == nil || d.pictureID(s) != in.Pin {
		fail(c, 409, "风险快照已变化，请返回主账户刷新")
		return
	}
	for _, p := range s.funds {
		if p.master != in.Master || p.currency != in.Currency {
			continue
		}
		src := &performanceSource{Pin: in.Pin, At: p.at.UTC().Format(time.RFC3339Nano), Rows: s.performance(p.bases, p.currency, p.digits)}
		if len(src.Rows) == 0 || len(src.Rows) > 4096 {
			fail(c, 409, "成交业绩不可用或超出单次导出范围")
			return
		}
		digest, err := fundDigest(q, src)
		if err != nil {
			internal(c, err)
			return
		}
		(reportService{d.db}).queue(c, q, digest, src)
		return
	}
	fail(c, 409, "主账户或币种不在当前快照")
}

func (r deskPerformance) groupLabel(axis string) string {
	switch axis {
	case "account":
		return r.Account
	case "trader":
		return r.Trader
	case "counter":
		return r.Counter + " · v" + r.CounterVersion
	}
	m, v := r.Market, r.Product
	if axis == "contract" {
		v = r.Contract
	}
	if m == "" {
		m = "未知市场"
	}
	if v == "" {
		v = "未记录"
	}
	return m + " · " + v
}
func (r deskPerformance) cells() []string {
	return []string{strconv.Itoa(r.Lines), strconv.Itoa(r.Executed), strconv.Itoa(r.Closed), r.Realized, r.Fee, r.Net}
}

func (job queuedReport) performanceWorkbook(ctx context.Context) ([]byte, int, error) {
	q, src := job.Query, job.Source
	if src == nil || len(src.Rows) == 0 || len(src.Rows) > 4096 {
		return nil, 0, errReportChanged
	}
	digest, err := fundDigest(q, src)
	if err != nil || digest != job.Revision {
		return nil, 0, errReportChanged
	}
	axis := q.Groups[0]
	metrics := []string{"成交委托笔数", "成交手数", "平仓手数", "平仓盈亏", "成交手续费", "扣费净额"}
	summary := [][]string{append([]string{performanceAxes[axis]}, metrics...)}
	lines := [][]string{append([]string{"交易账户", "交易员", "交易所", "品种", "合约", "柜台账户", "柜台版本"}, metrics...)}
	groups := map[string]deskPerformance{}
	var names []string
	for _, r := range src.Rows {
		key := r.groupLabel(axis)
		g, ok := groups[key]
		if !ok {
			names = append(names, key)
		}
		g.Lines += r.Lines
		g.Executed += r.Executed
		g.Closed += r.Closed
		g.Realized = closeAdd(g.Realized, r.Realized)
		g.Fee = closeAdd(g.Fee, r.Fee)
		g.Net = closeAdd(g.Net, r.Net)
		groups[key] = g
		lines = append(lines, append([]string{r.Account, r.Trader, r.Market, r.Product, r.Contract, r.Counter, r.CounterVersion}, r.cells()...))
	}
	slices.SortFunc(names, func(a, b string) int {
		if cmp := rateNumber(groups[b].Net).Cmp(rateNumber(groups[a].Net)); cmp != 0 {
			return cmp
		}
		return strings.Compare(a, b)
	})
	for _, key := range names {
		summary = append(summary, append([]string{key}, groups[key].cells()...))
	}
	notes := [][]string{{"交易员与柜台成交业绩", "模拟账簿全部已成交委托，按" + performanceAxes[axis] + "汇总"}, {"快照", src.Pin}, {"采集时间（UTC）", src.At}, {"交易日", q.From}, {"主账户", q.Filters["master"]}, {"币种", q.Filters["currency"]}, {"任务编号", job.ID}, {"核验版本", job.Revision}, {"扣费净额", "平仓盈亏归平仓交易员，扣除开平仓成交手续费，不含盯市及浮盈亏。柜台实收成本未知。"}}
	return writeReportSheets(ctx, reportSheet{"分组汇总", summary}, reportSheet{"成交明细", lines}, reportSheet{"统计口径", notes})
}
