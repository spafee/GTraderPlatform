package main

import (
	"slices"
	"strings"
	"time"
)

type reportColumn struct {
	Key   string `json:"key"`
	Label string `json:"label"`
	Unit  string `json:"unit"`
	Note  string `json:"note"`
	sql   string
}
type reportKind struct {
	Key           string         `json:"key"`
	Label         string         `json:"label"`
	Note          string         `json:"note"`
	Dimensions    []reportColumn `json:"dimensions"`
	Metrics       []reportColumn `json:"metrics"`
	DefaultGroups []string       `json:"defaultGroups"`
	DefaultMetric string         `json:"defaultMetric"`
	details       []reportColumn
	permissions   []string
	domains       []string
	// Independent facts that distinguish two detail rows after grouping.
	identity string
}

type reportQuery struct {
	Kind    string            `json:"kind"`
	From    string            `json:"from"`
	To      string            `json:"to"`
	Period  string            `json:"period"`
	Groups  []string          `json:"groups"`
	Filters map[string]string `json:"filters"`
	Detail  bool              `json:"detail"`
}

func reportDimensions(names string) []reportColumn {
	cols := []reportColumn{}
	labels := map[string]string{
		"riskScope": "对象范围", "riskTarget": "风险对象", "riskSource": "数据来源", "riskAction": "风险事项", "caseId": "申请编号",
		"term": "交易段", "ticks": "成交价（跳）", "period": "周期起日", "group": "账户组", "groupType": "组织类型", "account": "账户", "currency": "币种", "market": "交易所", "region": "监管市场", "country": "国家",
		"product": "品种", "contract": "合约", "side": "方向", "strategy": "策略", "venue": "通道", "state": "状态", "scope": "试算类型",
		"day": "业务日", "orderId": "委托编号", "fillId": "成交编号", "rawLots": "原始手数", "rawPrice": "原始价格", "price": "有效价",
		"fillStatus": "成交状态", "orderStatus": "委托状态", "batchId": "试算批次", "reason": "差异原因", "counterPrice": "柜台价",
		"multiplier": "乘数", "cutoff": "采样截止", "updatedAt": "账面更新时间", "fxRate": "对人民币结算汇率", "avgPrice": "开仓均价",
	}
	for _, key := range strings.Fields(names) {
		expr := key
		switch key {
		case "group":
			expr = "team"
		case "day":
			expr = "to_char(day,'YYYY-MM-DD')"
		}
		cols = append(cols, reportColumn{Key: key, Label: labels[key], sql: expr})
	}
	return cols
}
func reportMetric(key, label, unit, note, sql string) reportColumn {
	return reportColumn{key, label, unit, note, sql}
}
func strictSum(col string) string {
	return "CASE WHEN count(" + col + ")=count(*) THEN sum(" + col + ") END"
}

func reportCatalog() []reportKind {
	m := reportMetric
	rate := func(n, d string) string { return "round(100::numeric*(" + n + ")/nullif((" + d + "),0),4)" }
	endEquity := "sum(equity) FILTER (WHERE last_n=1)"
	endMargin := "sum(margin) FILTER (WHERE last_n=1)"
	risk := "CASE WHEN " + endEquity + ">0 THEN " + rate(endMargin, endEquity) + " END"
	equity := m("equity", "期末权益", "原币", "各户取所选范围最后一个有记录的业务日，再按币种相加", endEquity)
	margin := m("margin", "保证金占用", "原币", "各户最后一笔占用，不累加跨日快照", endMargin)
	usage := m("usage", "保证金使用率", "%", "期末保证金占期末正权益的比例", risk)
	pnl := m("pnl", "账面盈亏", "原币", "所选记录的账面盈亏之和，不拆分到策略或品种", "sum(pnl)")
	fee := m("fee", "手续费", "原币", "已在资金簿记载的费用，未分摊到成交", "sum(fee)")
	accounts := m("accounts", "账户数", "户", "有记录的去重账户数", "count(DISTINCT account)")
	lots := m("lots", "成交手数", "手", "更正后数量，冲销不计入", "sum(lots)")
	amount := m("amount", "成交金额", "原币", "有效价格 × 手数 × 成交时乘数；缺乘数则无值", strictSum("amount"))
	base := func(key, label, note, metric string, metrics ...reportColumn) reportKind {
		return reportKind{Key: key, Label: label, Note: note, Dimensions: reportDimensions("period group groupType account currency"), DefaultGroups: []string{"period", "account", "currency"},
			DefaultMetric: metric, Metrics: metrics, details: reportDimensions("day"), permissions: []string{"funds.read"}, domains: []string{"book"}, identity: "day,account,currency"}
	}
	days := m("samples", "账户日数", "户日", "仅统计有快照的账户和业务日", "sum(samples)")
	history := "人民币离线权益历史与当日资金簿。同日以资金簿为准。周期内缺日不补，周期末取各户最后一个样本。"
	daily := base("daily", "账户日报", history, "equity", equity, margin, usage, pnl, accounts, days)
	monthly := base("monthly", "账户月报", history+" 整月历史优先使用同版预聚合，明细下钻至每日。", "equity", equity, margin, usage, pnl, accounts, days)
	daily.domains = []string{"book", "history"}
	monthly.domains = daily.domains
	funds := base("funds", "资金报表", "整户资金簿按原币列示。仅同日直接结算汇率可用于折合人民币，缺报价不回退。", "equity",
		equity, m("balance", "余额", "原币", "账面余额", "sum(balance)"), margin, m("available", "可用", "原币", "已扣除保证金、冻结与申请占用", "sum(available)"),
		m("held", "申请占用", "原币", "待复核申请占用", "sum(held)"), m("baseEquity", "折合权益", "CNY", "逐户按本币结算规则取整后相加", strictSum("base_equity")), accounts)
	funds.details = reportDimensions("day updatedAt fxRate")
	net := "sum(pnl-fee)"
	profit := base("pnl", "盈亏报表", "仅资金簿可拆分平仓、持仓盈亏与费用。估算净额不等于结算确认值。", "net",
		pnl, m("realized", "平仓盈亏", "原币", "资金簿已实现损益", strictSum("realized")), m("unrealized", "持仓盈亏", "原币", "资金簿浮动损益", strictSum("unrealized")), fee,
		m("net", "扣费后盈亏", "原币", "账面盈亏减账面手续费，不含未知税费", net),
		m("returnRate", "扣费收益率", "%", "扣费后盈亏除以期初权益总和。缺少上一日权益或期初非正时留空", "CASE WHEN count(prev_equity)=count(*) AND sum(prev_equity)>0 THEN "+rate(net, "sum(prev_equity)")+" END"))
	fees := base("fees", "手续费统计", "账面手续费按账户及原币汇总。未取得交易所实收及返还凭据，手续费收入不可用。", "fee", fee,
		m("feeIncome", "手续费收入", "原币", "缺少实际收取与成本分解，保留未知", "NULL::numeric"), accounts)
	riskReport := base("risk", "风险报表", history+" 仅反映日末样本，权益回撤受资金划转影响，不作为净值回撤或生产风控结论。", "risk",
		equity, margin, m("risk", "期末风险度", "%", "保证金除以正权益", risk),
		m("riskChange", "风险度变化", "百分点", "各户期末合计风险度减期初合计风险度。单点或权益非正不计算",
			"CASE WHEN min(observations)>1 AND "+endEquity+">0 AND sum(equity) FILTER(WHERE first_n=1)>0 THEN round(100*("+endMargin+"/("+endEquity+")-sum(margin) FILTER(WHERE first_n=1)/sum(equity) FILTER(WHERE first_n=1)),4) END"),
		m("maxDrawdown", "最大权益回撤", "%", "各户在所选分组内，从已观测峰值到后续谷值的最大跌幅，取最差一户。需至少两个样本", "round(100*max(CASE WHEN observations>1 AND peak>0 THEN (peak-equity)/peak END),4)"))
	riskReport.permissions = []string{"risk.read", "funds.read"}
	riskReport.domains = daily.domains
	trade := func(key, label, note, metric, dims, details, identity string, metrics ...reportColumn) reportKind {
		k := base(key, label, note, metric, metrics...)
		k.Dimensions = reportDimensions("period group groupType account market region country product contract side " + dims)
		k.details = reportDimensions(details)
		k.identity = identity
		k.DefaultGroups = []string{"period", "account", "market"}
		if strings.Contains(dims, "currency") {
			k.DefaultGroups = append(k.DefaultGroups, "currency")
		}
		k.permissions = []string{"trades.read"}
		k.domains = []string{"trade"}
		return k
	}
	fills := trade("fills", "成交报表", "仅 simulation 局部开仓样本。未成交委托保留空成交编号。多笔成交时委托统计仅归首行，比例看汇总。策略为样本代码，通道为内部或外部。", "amount",
		"strategy venue currency", "day orderId fillId rawLots rawPrice price multiplier fillStatus orderStatus cutoff", "day,account,orderId,fillId",
		lots, amount, m("orders", "报单量", "笔", "含废单、未决、已撤，逐笔委托去重", "sum(order_count)"),
		m("cancelRate", "撤单率", "%", "有撤销量的委托笔数除以总委托笔数", rate("sum(cancel_count)", "sum(order_count)")),
		m("fillRate", "成交率", "%", "有效成交手数除以委托总手数，仅汇总行适用", "CASE WHEN NOT $6::boolean THEN "+rate("sum(lots)", "sum(ordered)")+" END"),
		m("fills", "成交笔数", "笔", "有效成交记录数", "count(*) FILTER(WHERE lots>0)"),
		m("activeAccounts", "活跃户数", "户", "有有效成交的去重账户数", "count(DISTINCT account) FILTER(WHERE lots>0)"),
		m("activity", "报单户活跃率", "%", "产生有效成交的去重户数占报单户数的比例", rate("count(DISTINCT account) FILTER(WHERE lots>0)", "count(DISTINCT account)")))
	positions := trade("positions", "持仓报表", "仅 simulation 开仓样本，不含昨仓、平仓及跨日结转。各账户、合约、方向取分组内最后一个有记录的快照。", "lots", "currency",
		"day avgPrice multiplier cutoff", "day,account,market,contract,side,currency,avgPrice,multiplier",
		m("lots", "持仓手数", "手", "按多空绝对手数合计", "sum(lots) FILTER(WHERE last_n=1)"),
		m("cost", "开仓金额", "原币", "按有效开仓价、手数与成交乘数精确重建，缺乘数则留空", "CASE WHEN count(*) FILTER(WHERE last_n=1 AND cost IS NULL)=0 THEN sum(cost) FILTER(WHERE last_n=1) END"), accounts)
	differences := trade("differences", "对账差异报表", "simulation 外部成交双边对账，包含一致与双方单边记录。数量差只对双边都有记录的项目计算。", "differences",
		"state", "day fillId price counterPrice reason cutoff", "day,account,fillId",
		m("records", "核对笔数", "笔", "内外部成交按业务日、账户及编号配对", "count(*)"),
		m("differences", "差异笔数", "笔", "非 matched 的记录", "count(*) FILTER(WHERE state<>'matched')"),
		m("differenceRate", "差异率", "%", "差异笔数除以核对笔数", rate("count(*) FILTER(WHERE state<>'matched')", "count(*)::numeric")),
		m("lotGap", "手数差", "手", "内部有效数量减柜台数量，单边记录存在时不计算", strictSum("lot_gap")))
	settlement := base("settlement", "结算报表", "仅管理端单户冻结试算档案。重算与更正各算一次，仅计批次与异常，不视为入账或正式平台回执。", "batches",
		m("batches", "试算批次", "批", "含历次版本", "count(*)"), m("pending", "待复核", "批", "归档待复核记录", "count(*) FILTER(WHERE state='pending')"),
		m("approved", "已复核", "批", "已复核通过的冻结试算", "count(*) FILTER(WHERE state='approved')"), m("issues", "问题数", "项", "各版本问题数合计，可能重复", "sum(issues)"))
	settlement.Dimensions = reportDimensions("period group groupType account scope state")
	settlement.DefaultGroups = []string{"period", "account", "state"}
	settlement.details = reportDimensions("day batchId")
	settlement.identity = "batchId"
	settlement.domains = []string{"trial"}
	settlement.permissions = []string{"settlement.read", "funds.read", "trades.read"}
	events := base("riskEvents", "风险事件统计", "按业务日统计风险申请，单户、账户组及主子账户申请各计一次。状态为当前管理复核结果，不代表已执行。", "cases",
		m("cases", "申请数", "笔", "每份风险申请计一次", "count(*)"),
		m("warnings", "预警申请", "笔", "仅风险预警申请", "count(*) FILTER (WHERE riskAction='warning')"),
		m("awaiting", "待复核", "笔", "尚未复核", "count(*) FILTER (WHERE state='pending')"),
		m("approvedCases", "已批准", "笔", "管理复核通过", "count(*) FILTER (WHERE state='approved')"),
		m("rejectedCases", "已驳回", "笔", "管理复核驳回", "count(*) FILTER (WHERE state='rejected')"))
	events.Dimensions = reportDimensions("period riskSource group groupType riskScope riskTarget currency riskAction state")
	events.DefaultGroups = []string{"period", "riskSource", "currency", "riskAction"}
	events.details = reportDimensions("day caseId")
	events.identity = "caseId"
	events.permissions = []string{"risk.read", "trades.read", "funds.read"}
	events.domains = []string{"risk_cases"}
	return []reportKind{daily, monthly, funds, fills, positions, profit, fees, riskReport, settlement, differences, events}
}

var reportKinds = reportCatalog()

func (k reportKind) allowed(p principal) bool {
	if !p.Can("report.read") || !p.Can("accounts.read") {
		return false
	}
	for _, perm := range k.permissions {
		if !p.Can(perm) {
			return false
		}
	}
	return true
}
func (k reportKind) dimension(name string) (reportColumn, bool) {
	for _, d := range k.Dimensions {
		if d.Key == name {
			return d, true
		}
	}
	return reportColumn{}, false
}
func (q reportQuery) validate(p principal) (reportKind, error) {
	var k reportKind
	for _, item := range availableReports(p) {
		if item.Key == q.Kind {
			k = item
			break
		}
	}
	if k.Key == "" {
		return k, reportError("未识别的报表类型")
	}
	if !k.allowed(p) {
		return k, errScope
	}
	start, e1 := time.Parse(time.DateOnly, q.From)
	end, e2 := time.Parse(time.DateOnly, q.To)
	if e1 != nil || e2 != nil || !opsDate(q.From) || !opsDate(q.To) || end.Before(start) || end.Sub(start) > 365*24*time.Hour {
		return k, reportError("请选择连续 1 至 366 个自然日")
	}
	if !slices.Contains([]string{"day", "week", "month", "quarter", "year"}, q.Period) || q.Kind == "daily" && q.Period != "day" || q.Kind == "monthly" && q.Period != "month" {
		return k, reportError("统计周期不适用于此报表")
	}
	if len(q.Groups) < 1 || len(q.Groups) > 5 {
		return k, reportError("请选择 1 至 5 个统计维度")
	}
	if (k.Key == "runCosts" || k.Key == "runBalances" || k.Key == "runPositions") && (!slices.Contains(q.Groups, "account") || !slices.Contains(q.Groups, "term")) {
		return k, reportError("此报表需保留交易账户和交易段")
	}
	if _, ok := k.dimension("currency"); ok && !slices.Contains(q.Groups, "currency") {
		return k, reportError("统计需保留币种分组")
	}
	for i, name := range q.Groups {
		if _, ok := k.dimension(name); !ok || slices.Contains(q.Groups[:i], name) {
			return k, reportError("无效或重复的分组维度")
		}
	}
	for name, value := range q.Filters {
		if _, ok := k.dimension(name); !ok || value != "" && !validText(value, 100) {
			return k, reportError("无效的筛选条件")
		}
	}
	return k, nil
}
