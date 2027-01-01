package main

import (
	"context"
	"errors"
	"fmt"
	"slices"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
)

type mandatePolicy struct {
	ChildScope string `json:"childScope,omitempty"`
	quantityLimits
	// Absent only on legacy payloads, whose manual permission was implicit.
	Manual           *bool    `json:"manual,omitempty"`
	RestrictCounters bool     `json:"restrictCounters,omitempty"`
	Counters         []string `json:"counters,omitempty"`
	Markets          []string `json:"markets"`
	Products         []string `json:"products"`
	Contracts        []string `json:"contracts"`
	Rights           []string `json:"rights"`
}

const mandateRights = "buy sell open close closeToday todayFirst market limit condition speculation hedge arbitrage day night auction strategy algorithm deposit withdraw overnight"

type mandateError string

func (e mandateError) Error() string { return string(e) }

const errMandateChanged = mandateError("申请、账户或模板已变化，请刷新后重新核对")

func (p mandatePolicy) grants(key string) bool { return slices.Contains(p.Rights, key) }
func mandateAll(codes []string) bool           { return len(codes) == 1 && codes[0] == "*" }
func mandateHas(codes []string, key string) bool {
	return mandateAll(codes) || slices.Contains(codes, key)
}

// Empty commodity lists mean no trading. Only an explicit wildcard expands
// permission to other instruments under the selected parents.
func (p mandatePolicy) validate(ctx context.Context, tx pgx.Tx) error {
	if p.ChildScope != "" && p.ChildScope != "restrict" && p.ChildScope != "independent" {
		return mandateError("子账户交易范围设置无效")
	}
	if _, err := p.numbers(); err != nil {
		return err
	}
	if p.RestrictCounters || len(p.Counters) > 0 {
		if !p.RestrictCounters || len(p.Counters) == 0 || len(p.Counters) > 100 || !uniqueValid(p.Counters, bindingCode.MatchString) {
			return mandateError("限制柜台时请指定 1 至 100 个不重复的柜台账户编号")
		}
		var count int
		if err := tx.QueryRow(ctx, "SELECT count(*) FROM manager_counter_accounts WHERE enabled AND code=ANY($1)", p.Counters).Scan(&count); err != nil {
			return err
		}
		if count != len(p.Counters) {
			return mandateError("柜台账户不存在或未启用")
		}
	}
	if p.grants("todayFirst") && (!p.grants("close") || !p.grants("closeToday")) {
		return mandateError("普通平仓优先平今须同时授予平仓和平今权限")
	}
	allowed := strings.Fields(mandateRights)
	if p.Markets == nil || p.Products == nil || p.Contracts == nil || p.Rights == nil || !uniqueValid(p.Rights, func(r string) bool { return slices.Contains(allowed, r) }) {
		return mandateError("交易权限不完整、重复或未定义")
	}
	if (len(p.Markets) == 0 || len(p.Products) == 0 || len(p.Contracts) == 0) && (len(p.Markets)+len(p.Products)+len(p.Contracts) > 0) {
		return mandateError("请完整指定市场、品种和合约，或清空三项以禁止交易")
	}
	for n, codes := range [][]string{p.Markets, p.Products, p.Contracts} {
		if len(codes) == 0 || n > 0 && mandateAll(codes) {
			continue
		}
		if len(codes) > 100 || !uniqueValid(codes, opsCode.MatchString) {
			return mandateError("代码无效、重复或超过 100 条")
		}
		var count int
		var err error
		switch n {
		case 0:
			err = tx.QueryRow(ctx, "SELECT count(*) FROM manager_ops_exchange WHERE code=ANY($1)", codes).Scan(&count)
		case 1:
			err = tx.QueryRow(ctx, "SELECT count(*) FROM manager_ops_product WHERE code=ANY($1) AND market=ANY($2)", codes, p.Markets).Scan(&count)
		case 2:
			err = tx.QueryRow(ctx, `SELECT count(*) FROM manager_ops_contract c JOIN manager_ops_product p ON p.code=c.product
    WHERE c.code=ANY($1) AND p.market=ANY($2) AND ($3 OR p.code=ANY($4))`, codes, p.Markets, mandateAll(p.Products), p.Products).Scan(&count)
		}
		if err != nil {
			return err
		}
		if count != len(codes) {
			return mandateError("请检查市场、品种和合约的代码及上下级关系")
		}
	}
	return nil
}

type mandateProbe struct {
	Account   string `json:"account"`
	Day       string `json:"day"`
	Action    string `json:"action"`
	At        string `json:"at"`
	Contract  string `json:"contract"`
	Direction string `json:"direction"`
	Offset    string `json:"offset"`
	OrderType string `json:"orderType"`
	Purpose   string `json:"purpose"`
	Mode      string `json:"mode"`
	Overnight bool   `json:"overnight"`
}

func (q mandateProbe) validate() bool {
	if !idPattern.MatchString(q.Account) || !opsDate(q.Day) {
		return false
	}
	if q.Action == "deposit" || q.Action == "withdraw" {
		return true
	}
	if q.Action != "order" || !opsCode.MatchString(q.Contract) {
		return false
	}
	_, err := time.Parse(time.RFC3339, q.At)
	if err != nil {
		return false
	}
	for _, pair := range [][2]string{{q.Direction, "buy sell"}, {q.Offset, "open close closeToday"}, {q.OrderType, "market limit condition"}, {q.Purpose, "speculation hedge arbitrage"}, {q.Mode, "manual strategy algorithm"}} {
		if !slices.Contains(strings.Fields(pair[1]), pair[0]) {
			return false
		}
	}
	return true
}

func mandateStatus(status, action, offset string) string {
	switch status {
	case "正常":
		return ""
	case "禁止交易":
		if action != "order" {
			return ""
		}
	case "只平仓":
		if action != "order" || (offset == "close" || offset == "closeToday") {
			return ""
		}
	}
	return "账户状态为" + status + "，此操作受限"
}

// Resolve all inputs within the caller's transaction. No external order is
// created. Missing or stale sources always yield a denial.
func (q mandateProbe) evaluate(ctx context.Context, tx pgx.Tx, status string, grant *mandateEntry) (string, error) {
	return q.evaluateWithMaster(ctx, tx, status, grant, nil)
}
func (q mandateProbe) evaluateWithMaster(ctx context.Context, tx pgx.Tx, status string, grant *mandateEntry, decision *familyDecision) (string, error) {
	if msg := mandateStatus(status, q.Action, q.Offset); msg != "" {
		return msg, nil
	}
	if grant == nil {
		return "指定日期无有效授权", nil
	}
	p := grant.Policy
	if q.Action != "order" {
		if !p.grants(q.Action) {
			return "未授予该资金操作权限", nil
		}
		return "", nil
	}
	var market, product, stage string
	var expired, pastLastTrade bool
	err := tx.QueryRow(ctx, `SELECT p.market,c.product,c.expires<$2::date,coalesce(c.lasttrade<$2::date,false),coalesce((
 SELECT stage FROM manager_ops_lifecycle WHERE contract=c.code AND day<=$2::date ORDER BY day DESC LIMIT 1),'')
 FROM manager_ops_contract c JOIN manager_ops_product p ON p.code=c.product WHERE c.code=$1`, q.Contract, q.Day).Scan(&market, &product, &expired, &pastLastTrade, &stage)
	if errors.Is(err, pgx.ErrNoRows) {
		return "合约未维护", nil
	}
	if err != nil {
		return "", err
	}
	route, err := resolveMarket(ctx, tx, q.Account, market)
	if err != nil {
		return "", err
	}
	if route.Managed && route.CloseOnly && q.Offset == "open" {
		return "本户或上级主账户只允许平仓", nil
	}
	if route.Managed && route.Denial != "" {
		return route.Denial, nil
	}
	if (p.RestrictCounters || len(p.Counters) > 0) && (!route.Managed || !slices.Contains(p.Counters, route.Counter)) {
		return "当前市场路由的柜台账户未授权", nil
	}
	if !slices.Contains(p.Markets, market) || !mandateHas(p.Products, product) || !mandateHas(p.Contracts, q.Contract) {
		return "市场、品种或合约未授权", nil
	}
	proof, reason, err := q.masterScope(ctx, tx, route.Master, market, product)
	if decision != nil {
		decision.MasterScope = proof
	}
	if err != nil || reason != "" {
		return reason, err
	}
	if pastLastTrade {
		return "已超过合约最后交易日", nil
	}
	if expired || (stage != "listed" && stage != "resumed") {
		return "合约尚无有效上市记录、已到期或不可交易", nil
	}
	at, err := time.Parse(time.RFC3339, q.At)
	if err != nil {
		return "", mandateError("无效的交易时刻")
	}
	var clock marketClockResult
	if err = resolveProductClock(ctx, tx, market, product, at, &clock); err != nil {
		return "", err
	}
	if clock.productBlocked() {
		return "该品种在指定时刻休市或不在品种交易时段内", nil
	}
	if clock.State != "session" || clock.TradingDay == nil || *clock.TradingDay != q.Day {
		return "未匹配指定交易日的有效交易时段", nil
	}
	checks := [][2]string{{clock.Phase, "交易时段"}, {q.Direction, "买卖方向"}, {q.Offset, "开平方向"}, {q.OrderType, "委托类型"}, {q.Purpose, "交易用途"}}
	if q.OrderType == "condition" {
		checks = append(checks, [2]string{"limit", "条件单触发后的限价委托"})
	}
	if q.Mode == "manual" && p.Manual != nil && !*p.Manual {
		return "手工交易未授权", nil
	}
	if q.Mode != "manual" {
		checks = append(checks, [2]string{q.Mode, "策略或程序化交易"})
	}
	if q.Overnight {
		if q.Offset != "open" {
			return "隔夜预留仅适用于开仓", nil
		}
		checks = append(checks, [2]string{"overnight", "隔夜持仓"})
	}
	for _, pair := range checks {
		if !p.grants(pair[0]) {
			return fmt.Sprintf("%s未授权", pair[1]), nil
		}
	}
	return "", nil
}
