package main

import (
	"archive/zip"
	"context"
	"encoding/hex"
	"io"
	"strconv"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/xuri/excelize/v2"
)

const periodKind = "familyPeriod"

var periodLabels = map[string]string{"master": "主账户", "account": "交易账户", "market": "交易所", "contract": "合约", "counter": "柜台账户"}

// This export derives from verified daily statements, never from generic SQL
// report dimensions. Enforce the full portfolio read scope at every job boundary.
func (q reportQuery) exportKind(p principal) (reportKind, error) {
	if q.Kind == performanceKind {
		return q.performanceKind(p)
	}
	if q.Kind != periodKind {
		return q.validate(p)
	}
	if !p.AllAccounts {
		return reportKind{}, errScope
	}
	for _, permission := range []string{"accounts.read", "funds.read", "trades.read", "settlement.read", "rates.read", "report.read", "report.export"} {
		if !p.Can(permission) {
			return reportKind{}, errScope
		}
	}
	if q.Period != "day" || len(q.Filters) != 0 || q.Detail || len(q.Groups) != 1 || (periodReport{From: q.From, To: q.To, Group: q.Groups[0]}).invalid() {
		return reportKind{}, reportError("跨日结算导出条件无效")
	}
	return reportKind{Key: periodKind, Label: "跨日结算分析"}, nil
}

// The quota lock covers admission only. The worker recomputes the entire
// snapshot and compares it with the displayed version before writing any file.
func exportStamp(ctx context.Context, tx pgx.Tx, p principal, k reportKind, q reportQuery, revision string) (reportStamp, error) {
	if k.Key != periodKind && k.Key != performanceKind {
		return reportSnapshot(ctx, tx, p, k, q)
	}
	if len(revision) != 64 {
		return reportStamp{}, reportError("跨日结算版本无效")
	}
	if _, err := hex.DecodeString(revision); err != nil {
		return reportStamp{}, reportError("跨日结算版本无效")
	}
	current, grants, err := reportPrincipal(ctx, tx, p.Username)
	if err != nil {
		return reportStamp{}, err
	}
	if _, err = q.exportKind(current); err != nil {
		return reportStamp{}, err
	}
	return reportStamp{grants: grants, revision: revision}, nil
}

func (job queuedReport) periodWorkbook(ctx context.Context, tx pgx.Tx) ([]byte, int, error) {
	ctx, cancel := context.WithTimeout(ctx, 15*time.Second)
	defer cancel()
	select {
	case periodSlot <- struct{}{}:
		defer func() { <-periodSlot }()
	case <-ctx.Done():
		return nil, 0, ctx.Err()
	}
	q := job.Query
	r := periodReport{From: q.From, To: q.To, Group: q.Groups[0], Groups: []*periodGroup{}, Checks: []periodCheck{}}
	if err := r.load(ctx, tx); err != nil {
		return nil, 0, err
	}
	if r.Revision != job.Revision || r.Days == 0 {
		return nil, 0, errReportChanged
	}
	return r.workbook(ctx, job.ID)
}

func (r periodReport) workbook(ctx context.Context, id string) ([]byte, int, error) {
	axis := periodLabels[r.Group]
	metrics := []string{"扣费净损益", "较初版变化", "持仓盈亏", "平仓盈亏", "手续费", "交易所费用", "公司收入"}
	amounts := func(m moneyFields) []string {
		return []string{m["net"], m["change"], m["holdingPnl"], m["closePnl"], m["fee"], m["cost"], m["income"]}
	}
	groups := [][]string{append([]string{axis, "币种", "缺失账簿日", "已更正账簿日", "更正次数"}, metrics...)}
	lines := [][]string{append([]string{"交易日", "账簿", "主账户", "交易账户", "交易所", "合约", "柜台账户", "币种", "版本", "异常"}, metrics...)}
	checks := [][]string{{"交易日", "柜台账户", "状态", "差异数"}}
	for _, g := range r.Groups {
		groups = append(groups, append([]string{g.Target, g.Currency, strconv.Itoa(g.Missing), strconv.Itoa(g.Corrected), strconv.Itoa(g.Corrections)}, amounts(g.Amounts)...))
		for _, l := range g.Lines {
			lines = append(lines, append([]string{l.Day, l.Stream, l.Master, l.Account, l.Market, l.Contract, l.Counter, g.Currency, l.Version, l.Issue}, amounts(l.Amounts)...))
		}
	}
	for _, c := range r.Checks {
		n := ""
		if c.Differences != nil {
			n = strconv.Itoa(*c.Differences)
		}
		checks = append(checks, []string{c.Day, c.Counter, c.Status, n})
	}
	notes := [][]string{{"跨日结算分析", "模拟结算，按" + axis + "及币种汇总。空白表示不可用或不适用。"}, {"版本", r.Revision}, {"日期", r.From + " 至 " + r.To}, {"结算日数", strconv.Itoa(r.Days)}, {"任务编号", id}, {"扣费净损益", "持仓盈亏 + 平仓盈亏 - 手续费"}, {"较初版变化", "最终核验版本与初版的扣费净损益之差"}, {"柜台核对", "同一柜台按日核对一次，差异数空白不等于零。"}}
	return writeReportSheets(ctx, reportSheet{"分组汇总", groups}, reportSheet{"账簿明细", lines}, reportSheet{"柜台核对", checks}, reportSheet{"统计口径", notes})
}

type reportSheet struct {
	name string
	rows [][]string
}

func writeReportSheets(ctx context.Context, sheets ...reportSheet) ([]byte, int, error) {
	book := excelize.NewFile()
	defer book.Close()
	book.SetZipWriter(func(w io.Writer) excelize.ZipWriter { return zip.NewWriter(&reportZipLimit{ctx, w, maxReportBytes}) })
	if err := book.SetSheetName("Sheet1", sheets[0].name); err != nil {
		return nil, 0, err
	}

	count := 0
	for i, sheet := range sheets {
		if sheet.name != "统计口径" {
			count += len(sheet.rows) - 1
		}
		if i > 0 {
			if _, err := book.NewSheet(sheet.name); err != nil {
				return nil, 0, err
			}
		}
		last, _ := excelize.ColumnNumberToName(len(sheet.rows[0]))
		if err := book.SetColWidth(sheet.name, "A", last, 23); err != nil {
			return nil, 0, err
		}
		if err := book.SetPanes(sheet.name, &excelize.Panes{Freeze: true, YSplit: 1, TopLeftCell: "A2", ActivePane: "bottomLeft"}); err != nil {
			return nil, 0, err
		}
		for n, row := range sheet.rows {
			if err := ctx.Err(); err != nil {
				return nil, 0, err
			}
			if err := book.SetSheetRow(sheet.name, "A"+strconv.Itoa(n+1), &row); err != nil {
				return nil, 0, err
			}
		}
	}
	if err := book.SetColWidth("统计口径", "B", "B", 85); err != nil {
		return nil, 0, err
	}
	buf, err := book.WriteToBuffer()
	if err != nil {
		return nil, 0, err
	}
	return buf.Bytes(), count, nil
}
