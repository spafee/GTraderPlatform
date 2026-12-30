package main

import (
	"context"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// Account grants in the management directory are unrelated to the run.
func nativeReader(c *gin.Context) bool { return readsRun(actor(c)) }
func readsRun(p principal) bool {
	mode, _ := profile()
	return mode == "runtime" && runtimeDay != "" && p.AllAccounts && !p.RunAccount && (p.Role == "admin" || p.Role == "viewer") && p.Can("accounts.read") && p.Can("trades.read") && p.Can("funds.read")
}

// Keep these reports on the normal grouping, saved-plan, detail and XLSX path.
// Only a checked execution has lots and ticks. Neither is a currency amount.
func availableReports(p principal) []reportKind {
	if runtimeDay == "" {
		return reportKinds
	}
	local := append([]reportKind(nil), reportKinds...)
	for n, k := range local {
		switch k.Key {
		case "fills", "positions", "differences":
			local[n].Note = "管理档案关联的平台交易记录。缺少合约乘数或币种时不做金额换算。"
		}
	}
	if !readsRun(p) || p.Role != "admin" {
		return local
	}
	m := reportMetric
	kind := func(key, label, note, dims, details string, metrics ...reportColumn) reportKind {
		return reportKind{Key: key, Label: label, Note: note, Dimensions: reportDimensions(dims), details: reportDimensions(details), identity: "line", DefaultGroups: []string{"period", "account", "term"}, Metrics: metrics, DefaultMetric: metrics[0].Key, permissions: []string{"funds.read", "trades.read"}}
	}
	return append([]reportKind{
		kind("runFills", "实际成交", "按更正后生效手数统计，不重复计入原始成交。", "period account term market contract side", "day orderId fillId ticks",
			m("lots", "成交手数", "手", "生效成交量", "sum(lots)"), m("records", "成交笔数", "笔", "生效记录", "count(*) FILTER (WHERE lots>0)")),
		kind("runOrders", "实际委托", "委托按交易段和账户归属，仅计原始订单一次。", "period account term market contract", "day orderId",
			m("orders", "委托笔数", "笔", "委托记录", "count(*)"), m("cancelled", "撤销量", "手", "实际撤销量", "sum(cancelled)"), m("rejected", "拒绝量", "手", "实际拒绝量", "sum(rejected)")),
		kind("runPositions", "实际持仓", "仅展示各交易段期末持仓，不跨段累加。", "period account term market contract side", "day", m("lots", "持仓手数", "手", "按方向列示", "sum(lots)")),
		kind("runBalances", "实际资金", "按交易账户和交易段显示原始最小单位。", "period account term", "day", m("balance", "余额", "最小单位", "段末余额", "sum(balance)"), m("available", "可用", "最小单位", "交易可用", "sum(available)"), m("fee", "手续费", "最小单位", "实际费用", "sum(fee)")),
		kind("runCosts", "实际费用", "原始最小货币单位，不换算人民币。仅按交易账户及交易段统计。", "period account term", "day orderId",
			m("fee", "手续费", "最小单位", "逐单记录", "sum(fee)"), m("margin", "已用保证金", "最小单位", "同段逐单占用", "sum(used_margin)")),
	}, local...)
}

func runReportSource(key string) string {
	var kind, fields string
	switch key {
	case "runOrders":
		kind = "order"
		fields = ",body->>'venue' AS market,body->>'instrument' AS contract,(body->>'cancelled')::numeric AS cancelled,(body->>'rejected')::numeric AS rejected"
	case "runFills":
		kind = "effective"
		fields = ",body->>'venue' AS market,body->>'instrument' AS contract,body->>'side' AS side,body->>'execution' AS fillId,body->>'ticks' AS ticks,(body->>'lots')::numeric AS lots"
	case "runPositions":
		kind = "fifo"
		fields = `,body->>'venue' AS market,body->>'instrument' AS contract,CASE WHEN (body->>'lots')::numeric>0 THEN '多' WHEN (body->>'lots')::numeric<0 THEN '空' ELSE '平' END AS side,abs((body->>'lots')::numeric) AS lots`
	case "runBalances":
		kind = "funds"
		fields = `,(body->>'balance')::numeric AS balance,(body->>'available')::numeric AS available,(body->>'fee')::numeric AS fee`
	case "runCosts":
		kind = "cost"
		fields = ",(body->>'fee')::numeric AS fee,(body->>'used_margin')::numeric AS used_margin"
	default:
		return ""
	}
	return `SELECT day,account,line,body->>'term' AS term,body->>'order' AS orderId` + fields + `
 FROM manager_v2_proofs CROSS JOIN parameters d
 WHERE run=$8 AND line>0 AND kind='` + kind + `' AND day BETWEEN d.start_day AND d.end_day`
}
func runReportStamp(ctx context.Context, tx pgx.Tx, k reportKind, grants string) (reportStamp, error) {
	run, _, ok := runtimeSource()
	var at time.Time
	if !ok {
		return reportStamp{}, errScope
	}
	if err := tx.QueryRow(ctx, "SELECT captured_at FROM manager_v2_checks WHERE run=$1 AND NOT frozen AND confirmed=segments", run).Scan(&at); err != nil {
		return reportStamp{}, err
	}
	if !at.Equal(runtimeCut) {
		return reportStamp{}, errVersion
	}
	digest, err := fundDigest(k.Key, grants, run, at.UnixMicro())
	return reportStamp{grants: grants, revision: digest}, err
}
