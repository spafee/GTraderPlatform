package main

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// A scenario is deliberately narrower than an order. No quantities, fills,
// device identities, trading commands or overrides are accepted.
type openingScenario struct {
	Account  string `json:"account"`
	Trader   string `json:"trader"`
	Contract string `json:"contract"`
	Day      string `json:"day"`
	At       string `json:"at"`
	Price    string `json:"price"`
}
type openingCheck struct {
	Item   string `json:"item"`
	State  string `json:"state"`
	Detail string `json:"detail"`
}
type openingReport struct {
	Previous string          `json:"previous,omitempty"`
	Scenario openingScenario `json:"scenario"`
	Checked  time.Time       `json:"checked"`
	Items    []openingCheck  `json:"items"`
}

func (r *openingReport) check(item, state, detail string) {
	r.Items = append(r.Items, openingCheck{item, state, detail})
}
func (a accounts) preopen(c *gin.Context) {
	var out openingReport
	if !readBody(c, &out.Scenario) {
		return
	}
	s := out.Scenario
	q := familyOrder{Trader: s.Trader, Price: s.Price, Lots: 1, mandateProbe: mandateProbe{Account: s.Account, Contract: s.Contract, Day: s.Day, At: s.At, Action: "order", Direction: "buy", Offset: "open", OrderType: "limit", Mode: "manual", Purpose: "speculation"}}
	at, err := time.Parse(time.RFC3339, s.At)
	if err != nil || at.Year() < 2000 || at.Year() > 2100 || !q.validate() || !bindingCode.MatchString(s.Trader) || !opsDecimal.MatchString(s.Price) || rateNumber(s.Price).Sign() <= 0 {
		fail(c, 400, "请核对交易员、子账户、交易日、合约、带时区的交易时刻和正数价格")
		return
	}
	ctx, cancel := context.WithTimeout(c.Request.Context(), 8*time.Second)
	defer cancel()
	err = pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		if err := tx.QueryRow(ctx, "SELECT transaction_timestamp()").Scan(&out.Checked); err != nil {
			return err
		}
		return out.inspect(ctx, tx, actor(c), q, at)
	})
	if err != nil {
		internal(c, err)
		return
	}
	c.Header("Cache-Control", "no-store")
	c.JSON(200, out)
}

func (r *openingReport) inspect(ctx context.Context, tx pgx.Tx, p principal, q familyOrder, at time.Time) error {
	status, versions, err := tradingVersions(ctx, tx, p, q.Account)
	if errors.Is(err, pgx.ErrNoRows) {
		r.check("交易账户", "blocked", "指定账户不存在或不可见")
		return nil
	}
	if err != nil {
		return err
	}
	var linked bool
	if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_account_traders t JOIN manager_accounts a ON a.id=t.account_id WHERE a.id=$1 AND t.trader=$2 AND a.purpose='交易账户' AND a.parent_id IS NOT NULL)`, q.Account, q.Trader).Scan(&linked); err != nil {
		return err
	}
	if !linked {
		r.check("交易账户", "blocked", "交易员未绑定该交易子账户")
		return nil
	}
	if status != "正常" {
		r.check("交易账户", "blocked", "账户状态为"+status)
	} else {
		r.check("交易账户", "ok", "已绑定交易子账户，状态正常")
	}
	if q.Day != tradeDay {
		r.check("模拟业务日", "review", "当前业务日 "+tradeDay+"，其他日期仅作规则预演")
	}
	devices, err := readDevicePolicy(ctx, tx, q.Trader)
	if err != nil {
		return err
	}
	d := devices.Current
	switch {
	case d.Version == 0 || len(d.Keys) == 0:
		r.check("登录策略", "blocked", "缺少已批准的登录策略或设备公钥")
	case d.Window.From != nil && at.Before(*d.Window.From) || d.Window.Until != nil && !at.Before(*d.Window.Until):
		r.check("登录策略", "blocked", "拟交易时刻不在交易员授权期内")
	case d.Restricted && len(d.Addresses) == 0:
		r.check("登录策略", "blocked", "已限制 MAC 地址，允许名单为空")
	case !d.Restricted:
		r.check("登录策略", "review", "已批准关闭 MAC 地址限制")
	default:
		r.check("登录策略", "ok", "已配置设备公钥及 MAC 允许名单，实际设备登录时核验")
	}
	g, err := currentMandate(ctx, tx, q.Account, q.Day)
	if err != nil {
		return err
	}
	if !versions.accepts(g) {
		r.check("授权回执", "blocked", "授权缺失、到期、未接收或账户版本已变化")
	} else {
		r.check("授权回执", "ok", "已接收授权 #"+g.ID)
	}
	ref, err := rateReference(ctx, tx, q.Contract)
	var issue rateIssue
	if errors.As(err, &issue) {
		r.check("合约", "blocked", issue.Error())
		return nil
	}
	if err != nil {
		return err
	}
	var tradable bool
	var lastTrade string
	err = tx.QueryRow(ctx, `SELECT c.expires >= $2::date AND coalesce((SELECT stage FROM manager_ops_lifecycle WHERE contract=c.code AND day<=$2::date ORDER BY day DESC LIMIT 1),'') IN ('listed','resumed') AND c.tick>0 AND EXISTS(SELECT FROM manager_ops_rule WHERE contract=c.code AND day=$2::date),coalesce(to_char(c.lasttrade,'YYYY-MM-DD'),'') FROM manager_ops_contract c WHERE c.code=$1`, q.Contract, q.Day).Scan(&tradable, &lastTrade)
	if err != nil {
		return err
	}
	if lastTrade == "" {
		r.check("最后交易日", "review", "未单独维护最后交易日，仍检查到期日和上市状态")
	} else if q.Day > lastTrade {
		r.check("最后交易日", "blocked", "已超过最后交易日 "+lastTrade)
	} else {
		r.check("最后交易日", "ok", lastTrade)
	}
	if q.Day > lastTrade && lastTrade != "" {
		r.check("合约", "blocked", "已超过合约最后交易日")
	} else if !tradable || ref.Multiplier <= 0 {
		r.check("合约", "blocked", "请核对上市状态、到期日、乘数、价位和当日交易规则")
	} else {
		r.check("合约", "ok", fmt.Sprintf("%s · %s · 乘数 %d", ref.Market, ref.Product, ref.Multiplier))
	}
	if err := r.productSpec(ctx, tx, q.Contract); err != nil {
		return err
	}
	var clock marketClockResult
	err = resolveProductClock(ctx, tx, ref.Market, ref.Product, at, &clock)
	if err != nil && !errors.Is(err, errWallClock) && !errors.Is(err, pgx.ErrNoRows) {
		return err
	}
	validDay := err == nil && clock.State == "session" && clock.TradingDay != nil && *clock.TradingDay == q.Day
	if clock.productBlocked() {
		r.check("交易日与时段", "blocked", "该品种在指定时刻休市或不在品种交易时段内")
	} else if !validDay {
		r.check("交易日与时段", "blocked", "拟交易时刻未匹配该交易日的有效时段")
	} else {
		r.check("交易日与时段", "ok", clock.Timezone+" · "+clock.Local)
	}
	route, err := resolveMarket(ctx, tx, q.Account, ref.Market)
	if err != nil {
		return err
	}
	switch {
	case route.Denial != "":
		r.check("柜台路由", "blocked", route.Denial)
	case route.CloseOnly:
		r.check("柜台路由", "blocked", "本户或主账户只允许平仓")
	default:
		r.check("柜台路由", "ok", route.Master+" → "+route.Counter+" · 已启用")
	}
	r.check("柜台连接", "review", "离线环境无实盘连接回执，需另行核对")
	if err = r.terms(ctx, tx, q, ref); err != nil {
		return err
	}
	if validDay {
		// Compile uses only the read transaction. No desk, owner or admission call.
		decision := familyDecision{Account: q.Account}
		reason, e := q.compile(ctx, tx, p, &decision, nil)
		if errors.As(e, &issue) || errors.Is(e, errCurrencyRule) {
			reason = e.Error()
		} else if e != nil {
			return e
		}
		switch {
		case reason != "":
			r.check("一手买开试算", "blocked", reason)
		case decision.margin > decision.available || decision.fee > decision.available-decision.margin || decision.margin > decision.total || decision.fee > decision.total-decision.margin:
			r.check("一手买开试算", "blocked", "本户或主子合计静态额度不足")
		default:
			r.check("一手买开试算", "ok", "通过静态规则与资金核对，未计交易核心实时占用")
		}
	} else {
		r.check("一手买开试算", "review", "时段未确认，未试算准入")
	}
	return r.settlement(ctx, tx, q, clock, validDay)
}

func (r *openingReport) terms(ctx context.Context, tx pgx.Tx, q familyOrder, ref rateContract) error {
	if err := r.fx(ctx, tx, ref.Currency, q.Day); err != nil {
		return err
	}
	s, err := loadRateSnapshot(ctx, tx, q.Account, q.Contract, q.Day)
	var quote rateResult
	if err == nil {
		quote, err = q.orderQuote(s, q.rateTrial(1))
	}
	var issue rateIssue
	if errors.As(err, &issue) || errors.Is(err, errCurrencyRule) {
		r.check("保证金与手续费", "blocked", err.Error())
		return nil
	}
	if err != nil {
		return err
	}
	if quote.Margin.Amount == "" || quote.Fee.Amount == "" {
		r.check("保证金与手续费", "blocked", "缺少完整的保证金或手续费依据")
	} else {
		r.check("保证金与手续费", "ok", "一手保证金 "+quote.Margin.Amount+" · 开仓手续费 "+quote.Fee.Amount+" "+ref.Currency)
	}
	return nil
}

func (r *openingReport) fx(ctx context.Context, tx pgx.Tx, currency, day string) error {
	if currency == "CNY" {
		r.check("结算汇率", "ok", "人民币本币无需折算")
	} else {
		var fx, recorded string
		var version int
		var current bool
		// A prior record explains a missing fixing but never supplies today's rate.
		err := tx.QueryRow(ctx, `SELECT rate::text,to_char(day,'YYYY-MM-DD'),version,day=$2::date
 FROM manager_ops_fx WHERE base=$1 AND quote='CNY' AND basis='settlement' AND day<=$2::date
 ORDER BY day DESC LIMIT 1`, currency, day).Scan(&fx, &recorded, &version, &current)
		missing := "缺少当日 " + currency + " 对人民币结算汇率"
		switch {
		case errors.Is(err, pgx.ErrNoRows):
			r.check("结算汇率", "review", missing)
		case err != nil:
			return err
		case !current:
			r.check("结算汇率", "review", fmt.Sprintf("%s · 最近记录 %s · 版本 %d，未沿用", missing, recorded, version))
		case !opsDecimal.MatchString(fx) || rateNumber(fx).Sign() <= 0:
			r.check("结算汇率", "review", fmt.Sprintf("%s / CNY · 版本 %d 数值异常，请核对当日结算汇率", currency, version))
		default:
			r.check("结算汇率", "ok", fmt.Sprintf("%s / CNY · %s · 版本 %d", currency, fx, version))
		}
	}
	return nil
}

func (r *openingReport) settlement(ctx context.Context, tx pgx.Tx, q familyOrder, clock marketClockResult, validDay bool) error {
	var stream string
	var count int
	err := tx.QueryRow(ctx, `SELECT p.stream,(SELECT count(*) FROM manager_market_runs r WHERE r.market=p.stream AND NOT r.superseded AND NOT r.closed
 AND r.data#>>'{steps,cutoff}'='done' AND r.data#>>'{steps,publish}' IS DISTINCT FROM 'done')
 FROM manager_portfolio p WHERE p.account_id=$1 AND p.contract=$2 AND p.market=$3`, q.Account, q.Contract, clock.Market).Scan(&stream, &count)
	if errors.Is(err, pgx.ErrNoRows) {
		r.check("上日结算", "review", "未找到当前账户合约的组合账簿")
		return nil
	}
	if err != nil {
		return err
	}
	if count > 0 {
		r.check("当前待上场", "review", fmt.Sprintf("%s · %d/%d 批", stream, count, pendingMarketDays))
	}
	if !validDay || clock.Previous == nil {
		r.check("上日结算", "review", "缺少可确认的上一交易日")
		return nil
	}
	var contiguous bool
	err = tx.QueryRow(ctx, `SELECT count(*)=$3::date-$2::date FROM manager_ops_calendar WHERE market=$1 AND day>=$2::date AND day<$3::date`, clock.Market, *clock.Previous, q.Day).Scan(&contiguous)
	if err != nil {
		return err
	}
	if !contiguous {
		r.check("上日结算", "review", "交易日历不连续，无法确认上一交易日")
		return nil
	}
	r.Previous = *clock.Previous
	h := ledgerHistory{Stream: stream, Day: r.Previous}
	var problem rollIssue
	if err = verifiedHistory(ctx, tx, &h); errors.As(err, &problem) {
		r.check("上日结算", "review", h.Day+" · "+problem.reason)
		return nil
	}
	if err != nil {
		return err
	}
	if h.Account != q.Account || h.Contract != q.Contract || h.Market != clock.Market {
		r.check("上日结算", "blocked", "账簿归属与结算历史不一致")
		return nil
	}
	r.check("上日结算", "ok", h.Day+" · 组合账簿已上场，第 "+h.Items[len(h.Items)-1].Version+" 版")
	return nil
}

// Compare exact database decimals. A template discrepancy needs review but
// must not rewrite the contract used for pricing, margin or settlement.
func (r *openingReport) productSpec(ctx context.Context, tx pgx.Tx, contract string) error {
	var version int
	var matches bool
	var unit, m, tick, cm, ct string
	err := tx.QueryRow(ctx, `SELECT s.version,s.multiplier=c.multiplier AND s.tick=c.tick,s.tradeunit,s.multiplier::text,s.tick::text,c.multiplier::text,c.tick::text
 FROM manager_ops_contract c JOIN manager_ops_productspec s ON s.product=c.product WHERE c.code=$1`, contract).Scan(&version, &matches, &unit, &m, &tick, &cm, &ct)
	if errors.Is(err, pgx.ErrNoRows) {
		r.check("品种规格", "review", "未维护品种规格，请核对合约乘数和最小变动价位")
		return nil
	}
	if err != nil {
		return err
	}
	description := fmt.Sprintf("品种版本 %d · 乘数 %s · 最小变动价位 %s · %s", version, m, tick, unit)
	if matches {
		r.check("品种规格", "ok", description)
	} else {
		r.check("品种规格", "review", description+"。合约乘数 "+cm+"，最小变动价位 "+ct+"，请核对差异，仍按合约值计算")
	}
	return nil
}
