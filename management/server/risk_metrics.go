package main

import (
	"context"
	"errors"
	"math/big"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
)

type riskScope struct {
	Source   string `json:"source"`
	Day      string `json:"day"`
	Scope    string `json:"scope"`
	Target   string `json:"target"`
	Currency string `json:"currency"`
}
type riskMember struct {
	ID          string     `json:"id"`
	Name        string     `json:"name"`
	Version     int64      `json:"version"`
	Cutoff      string     `json:"cutoff"`
	AsOf        *time.Time `json:"asOf"`
	Complete    bool       `json:"complete"`
	BookVersion int64      `json:"bookVersion"`
	BookTime    *time.Time `json:"bookTime"`
}
type riskMetric struct {
	Key         string `json:"key"`
	Label       string `json:"label"`
	Unit        string `json:"unit"`
	Description string `json:"description"`
	Value       string `json:"value"`
	Missing     string `json:"missing"`
	Limit       string `json:"limit"`
	Min         bool   `json:"min"`
	Version     int    `json:"version"`
	Breach      *bool  `json:"breach"`
	exact       *big.Rat
}
type riskPosition struct {
	Contract string `json:"contract"`
	Side     string `json:"side"`
	Lots     string `json:"lots"`
}
type riskMark struct {
	At  time.Time `json:"at"`
	PnL string    `json:"pnl"`
}
type riskSnapshot struct {
	Marks []riskMark `json:"marks"`
	riskScope
	Members   []riskMember   `json:"members"`
	Metrics   []riskMetric   `json:"metrics"`
	Positions []riskPosition `json:"positions"`
	Complete  bool           `json:"complete"`
	TradeGap  string         `json:"tradeGap"`
	FundGap   string         `json:"fundGap"`
	Revision  string         `json:"revision"`
}

type riskProblem struct {
	code int
	msg  string
}

func (e riskProblem) Error() string    { return e.msg }
func riskInvalid(msg string) error     { return riskProblem{400, msg} }
func riskDecimal(text string) *big.Rat { v, _ := new(big.Rat).SetString(text); return v }

func (s *riskSnapshot) add(key, label, unit, note, value, missing string) *riskMetric {
	m := riskMetric{Key: key, Label: label, Unit: unit, Description: note, Value: value, Min: key == "equity" || key == "available"}
	if value == "" {
		m.Missing = missing
	} else {
		m.exact = riskDecimal(value)
	}
	s.Metrics = append(s.Metrics, m)
	return &s.Metrics[len(s.Metrics)-1]
}
func (s *riskSnapshot) percent(key, label, note, top, bottom, missing string) {
	m := s.add(key, label, "%", note, "", missing)
	if top == "" || bottom == "" || riskDecimal(bottom).Sign() <= 0 {
		return
	}
	m.exact = new(big.Rat).Quo(riskDecimal(top), riskDecimal(bottom))
	m.exact.Mul(m.exact, big.NewRat(100, 1))
	m.Value = strings.TrimRight(strings.TrimRight(m.exact.FloatString(8), "0"), ".")
	m.Missing = ""
}

func (q riskScope) args() []any { return []any{q.Source, q.Day, q.Scope, q.Target, q.Currency} }
func (q riskScope) members(ctx context.Context, tx pgx.Tx, p principal, lock bool) ([]riskMember, error) {
	if !opsDate(q.Day) || !opsCurrency.MatchString(q.Currency) || q.Source != "simulation" && q.Source != "platform" {
		return nil, riskInvalid("请核对日期、来源及计价币种")
	}
	sql := "SELECT id,name,version,group_name FROM manager_accounts WHERE "
	switch q.Scope {
	case "account":
		sql += "id=$1"
	case "group":
		if !p.managesGroup(q.Target) {
			return nil, riskProblem{403, "共享指标需要完整账户组授权"}
		}
		sql += "group_name=$1"
	case "family":
		var group string
		err := tx.QueryRow(ctx, "SELECT group_name FROM manager_accounts WHERE level='主账户' AND id=$1", q.Target).Scan(&group)
		if errors.Is(err, pgx.ErrNoRows) || err == nil && !p.managesGroup(group) {
			return nil, riskProblem{404, "主账户不可用或未取得完整组授权"}
		}
		if err != nil {
			return nil, err
		}
		sql += "(id=$1 OR parent_id=$1)"
	default:
		return nil, riskInvalid("请选择单账户、账户组或主子账户")
	}
	if !validText(q.Target, 40) {
		return nil, riskInvalid("请选择风险观察对象")
	}
	sql += " ORDER BY id"
	if lock {
		sql += " FOR SHARE"
	}
	rows, err := tx.Query(ctx, sql, q.Target)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var members []riskMember
	for rows.Next() {
		var row riskMember
		var group string
		if err := rows.Scan(&row.ID, &row.Name, &row.Version, &group); err != nil {
			return nil, err
		}
		if !p.includesAccount(row.ID, group) {
			return nil, riskProblem{404, "账户不在授权范围"}
		}
		members = append(members, row)
	}
	if err := rows.Err(); err != nil {
		return nil, err
	}
	if len(members) == 0 {
		return nil, riskProblem{404, "找不到可见的账户范围"}
	}
	return members, nil
}

// Funding and trading are separate observations. The platform stream carries
// no local cash book. Missing member rows preclude a shared total.
func (s *riskSnapshot) funds(ctx context.Context, tx pgx.Tx, ids []string) error {
	var equity, margin, occupied, available, pnl, loss, drawdown string
	if s.Source != "simulation" {
		s.FundGap = "平台交易投影没有同源资金账面"
	} else {
		rows, err := tx.Query(ctx, `SELECT account_id,version,updated_at FROM manager_fund_balances
  WHERE account_id=ANY($1::text[]) AND day=$2::text::date AND currency=$3 ORDER BY account_id`, ids, s.Day, s.Currency)
		if err != nil {
			return err
		}
		index := map[string]int{}
		for i, id := range ids {
			index[id] = i
		}
		n := 0
		for rows.Next() {
			var id string
			var t time.Time
			var version int64
			if err := rows.Scan(&id, &version, &t); err != nil {
				rows.Close()
				return err
			}
			m := &s.Members[index[id]]
			m.BookVersion = version
			t = t.UTC()
			m.BookTime = &t
			n++
		}
		rows.Close()
		if err := rows.Err(); err != nil {
			return err
		}
		if n == len(ids) {
			err := tx.QueryRow(ctx, `SELECT sum(equity)::text,sum(margin)::text,
    sum(margin+frozen_margin+frozen_fee+held)::text,sum(available)::text,sum(pnl)::text,
    greatest(-sum(pnl),0)::text FROM manager_fund_balances
    WHERE account_id=ANY($1::text[]) AND day=$2::text::date AND currency=$3`, ids, s.Day, s.Currency).
				Scan(&equity, &margin, &occupied, &available, &pnl, &loss)
			if err != nil {
				return err
			}
		} else {
			s.FundGap = "部分或全部成员缺少指定日期、币种的资金账面"
		}
		if s.Currency == "CNY" && s.Day <= tradeDay {
			// Daily P&L is independent of transfers. Do not infer intraday peaks from
			// daily marks or use a daily value to reconstruct a missing available balance.
			var dailyEquity, dailyMargin, dailyPnL, dailyLoss, dd *string
			err := tx.QueryRow(ctx, `WITH marks AS (
    SELECT account_id,trade_day AS day,equity,margin,pnl FROM manager_history WHERE account_id=ANY($1::text[]) AND trade_day<=$2::text::date
    UNION ALL SELECT account_id,day,equity,margin,pnl FROM manager_fund_balances
     WHERE account_id=ANY($1::text[]) AND day=$2::text::date AND currency='CNY'
    ), daily AS (SELECT day,sum(equity) equity,sum(margin) margin,sum(pnl) pnl FROM marks
      GROUP BY day HAVING count(*)=cardinality($1::text[]) ORDER BY day DESC LIMIT 90),
    rolling AS (SELECT *,sum(pnl) OVER(ORDER BY day) cumulative FROM daily),
    history AS (SELECT *,greatest(0,max(cumulative) OVER(ORDER BY day))-cumulative decline FROM rolling)
    SELECT max(equity) FILTER(WHERE day=$2::text::date)::text,max(margin) FILTER(WHERE day=$2::text::date)::text,
    max(pnl) FILTER(WHERE day=$2::text::date)::text,max(greatest(-pnl,0)) FILTER(WHERE day=$2::text::date)::text,
    CASE WHEN count(*)>=2 AND max(day)=$2::text::date THEN max(decline)::text END FROM history`, ids, s.Day).
				Scan(&dailyEquity, &dailyMargin, &dailyPnL, &dailyLoss, &dd)
			if err != nil {
				return err
			}
			if dailyEquity != nil && s.Day < tradeDay {
				equity, margin, pnl, loss = *dailyEquity, *dailyMargin, *dailyPnL, *dailyLoss
				s.FundGap = "历史日样本没有冻结与可用明细"
			}
			if dd != nil {
				drawdown = *dd
			}
		}
	}
	basis := s.FundGap
	if basis == "" {
		basis = "权益非正，比例不可用"
	}
	s.add("equity", "最低权益", s.Currency, "同币种权益合计", equity, s.FundGap)
	s.add("available", "最低可用", s.Currency, "已扣保证金、冻结及资金申请占用", available, s.FundGap)
	s.add("occupied", "资金占用", s.Currency, "持仓保证金、冻结保证金、冻结手续费与资金申请占用", occupied, s.FundGap)
	s.percent("risk", "风险度", "持仓保证金 ÷ 权益", margin, equity, basis)
	s.add("pnl", "当日盈亏", s.Currency, "交易盈亏，不含出入金", pnl, s.FundGap)
	s.add("loss", "当前亏损", s.Currency, "当日交易盈亏为负时按绝对值", loss, s.FundGap)
	s.add("dailyDrawdown", "日频回撤", s.Currency, "近 90 个共同样本日累计交易损益自峰值的最大跌幅金额", drawdown, "缺少至少两日完整本币损益样本")
	return s.intraday(ctx, tx, ids)
}

// Compare observed marks only. A partial member or different cutoff cannot
// become a family/group drawdown. Preserve timestamps for a reproducible review.
func (s *riskSnapshot) intraday(ctx context.Context, tx pgx.Tx, ids []string) error {
	var loss, drawdown string
	if s.Source == "simulation" {
		rows, err := tx.Query(ctx, `SELECT m.observed_at,sum(m.pnl)::text,count(*)=$4,bool_and(m.observed_at=c.as_of)
    FROM manager_risk_marks m JOIN manager_trade_cuts c USING(source,day,account_id,cutoff)
    WHERE m.source='simulation' AND m.day=$1::text::date AND m.account_id=ANY($2::text[]) AND m.currency=$3
     AND m.observed_at<=c.as_of GROUP BY m.observed_at ORDER BY m.observed_at`, s.Day, ids, s.Currency, len(ids))
		if err != nil {
			return err
		}
		defer rows.Close()
		complete, atCut := true, false
		peak, maxLoss, maxDrop := new(big.Rat), new(big.Rat), new(big.Rat)
		for rows.Next() {
			var m riskMark
			var covered bool
			if err := rows.Scan(&m.At, &m.PnL, &covered, &atCut); err != nil {
				return err
			}
			m.At = m.At.UTC()
			s.Marks = append(s.Marks, m)
			complete = complete && covered
			pnl := riskDecimal(m.PnL)
			if pnl.Cmp(peak) > 0 {
				peak.Set(pnl)
			}
			if v := new(big.Rat).Neg(pnl); v.Cmp(maxLoss) > 0 {
				maxLoss.Set(v)
			}
			if v := new(big.Rat).Sub(peak, pnl); v.Cmp(maxDrop) > 0 {
				maxDrop.Set(v)
			}
		}
		if err := rows.Err(); err != nil {
			return err
		}
		if complete && atCut && len(s.Marks) > 1 {
			digits, method, err := currencyRule(ctx, tx, s.Currency)
			if err != nil {
				return err
			}
			if loss, err = moneyText(maxLoss, digits, method); err != nil {
				return err
			}
			if drawdown, err = moneyText(maxDrop, digits, method); err != nil {
				return err
			}
		} else {
			s.Marks = nil
		}
	}
	s.add("intraday", "日内最大亏损", s.Currency, "日内合成观测点中，交易损益相对开账零点的最大亏损金额", loss, "缺同一截止的完整日内损益样本")
	s.add("drawdown", "日内最大回撤", s.Currency, "日内合成损益从先前峰值到后续低点的最大跌幅金额", drawdown, "缺同一截止的完整日内损益样本")
	return nil
}

func (s *riskSnapshot) trades(ctx context.Context, tx pgx.Tx, ids []string) error {
	args := []any{s.Source, s.Day, ids}
	const cuts = `WITH cuts AS (SELECT account_id,source,day,cutoff,as_of FROM manager_trade_cuts
 WHERE source=$1 AND day=$2::text::date AND account_id=ANY($3::text[])) `
	rows, err := tx.Query(ctx, `SELECT account_id,cutoff::text,as_of,complete FROM manager_trade_cuts
 WHERE source=$1 AND day=$2::text::date AND account_id=ANY($3::text[])`, args...)
	if err != nil {
		return err
	}
	indexes := map[string]int{}
	for i, id := range ids {
		indexes[id] = i
	}
	s.Complete = true
	var first time.Time
	count := 0
	for rows.Next() {
		var id, cutoff string
		var at time.Time
		var complete bool
		if err := rows.Scan(&id, &cutoff, &at, &complete); err != nil {
			rows.Close()
			return err
		}
		at = at.UTC()
		member := &s.Members[indexes[id]]
		member.Cutoff, member.AsOf, member.Complete = cutoff, &at, complete
		if !complete {
			s.Complete = false
		}
		if count == 0 {
			first = at
		} else if !first.Equal(at) {
			s.TradeGap = "各户截止时刻不同，不能合计"
		}
		count++
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		return err
	}
	if count != len(ids) {
		s.TradeGap = "缺少部分或全部账户的同源交易投影"
	}
	if s.Scope != "account" && !s.Complete && s.TradeGap == "" {
		s.TradeGap = "账户交易投影为子集，不能推断全组或主子共享持仓与委托"
	}
	if s.TradeGap != "" {
		s.Complete = false
	}
	var total, net, one, orderLots, amount, submits, cancels, frequency, cancelFrequency, pending, abnormal, symbol, product, market string
	if s.TradeGap == "" {
		// Positions project effective openings only. Corrections/reversals have
		// already been applied; never re-add raw fills to this projection.
		err = tx.QueryRow(ctx, cuts+`, positions AS(
   SELECT p.market,p.product,p.contract,p.side,sum(p.quantity) qty FROM manager_trade_positions p
   JOIN cuts USING(source,day,account_id,cutoff) WHERE p.at<=cuts.as_of GROUP BY p.market,p.product,p.contract,p.side)
   SELECT coalesce(sum(qty)::text,''),coalesce(max(qty)::text,''),
   coalesce((SELECT max(abs(x))::text FROM (SELECT sum(CASE WHEN side='多' THEN qty ELSE -qty END) x FROM positions GROUP BY contract) net),''),
   coalesce((SELECT max(x)::text FROM (SELECT sum(qty) x FROM positions GROUP BY contract) a),''),
   coalesce((SELECT max(x)::text FROM (SELECT sum(qty) x FROM positions GROUP BY product) a),''),
   coalesce((SELECT max(x)::text FROM (SELECT sum(qty) x FROM positions GROUP BY market) a),'')
   FROM positions`, args...).Scan(&total, &one, &net, &symbol, &product, &market)
		if err != nil {
			return err
		}
		if s.Scope == "account" {
			pos, err := tx.Query(ctx, cuts+`SELECT contract,side,quantity::text FROM manager_trade_positions JOIN cuts USING(source,day,account_id,cutoff)
      WHERE quantity>0 AND at<=cuts.as_of ORDER BY contract,side`, args...)
			if err != nil {
				return err
			}
			s.Positions, err = pgx.CollectRows(pos, pgx.RowToStructByPos[riskPosition])
			if err != nil {
				return err
			}
		}
		err = tx.QueryRow(ctx, cuts+`, orders AS (
   SELECT o.*,count(*) OVER (ORDER BY o.at RANGE BETWEEN interval '59.999999 seconds' PRECEDING AND CURRENT ROW) per_minute
   FROM manager_trade_orders o JOIN cuts c USING(source,day,account_id,cutoff) WHERE o.at<=c.as_of),
   withdrawals AS (
    SELECT count(*) OVER (ORDER BY e.at RANGE BETWEEN interval '59.999999 seconds' PRECEDING AND CURRENT ROW) per_minute
    FROM manager_trade_events e JOIN cuts c USING(source,day,account_id,cutoff) WHERE e.at<=c.as_of AND e.event='canceled')
   SELECT coalesce(max(quantity)::text,''),
    CASE WHEN count(*) FILTER(WHERE currency IS NULL OR multiplier IS NULL OR price IS NULL)>0 THEN ''
       ELSE coalesce((max(quantity*price*multiplier) FILTER(WHERE currency=$4))::text,'') END,
    count(*)::text,coalesce(max(per_minute)::text,''),(SELECT count(*)::text FROM withdrawals),
    (SELECT coalesce(max(per_minute),0)::text FROM withdrawals),
    count(*) FILTER(WHERE status='pending')::text,count(*) FILTER(WHERE status='abnormal')::text FROM orders`, append(args, s.Currency)...).
			Scan(&orderLots, &amount, &submits, &frequency, &cancels, &cancelFrequency, &pending, &abnormal)
		if err != nil {
			return err
		}
	}
	why := s.TradeGap
	if why == "" {
		why = "当前交易投影缺少对应明细"
	}
	s.add("position", "总持仓", "手", "合约、方向持仓手数合计", total, why)
	s.add("net", "净持仓", "手", "按合约取多空净额绝对值最大值", net, why)
	s.add("side", "单边持仓", "手", "同一合约、同一方向持仓最大手数", one, why)
	s.add("quantity", "单笔最大数量", "手", "原始委托数量最大值", orderLots, why)
	amountWhy := s.TradeGap
	if amountWhy == "" {
		amountWhy = "缺指定币种委托或缺乘数、币种、报价"
	}
	s.add("notional", "单笔最大金额", s.Currency, "同币种委托价 × 委托手数 × 快照乘数", amount, amountWhy)
	s.add("orders", "报单频率", "笔/分钟", "任意连续 60 秒内报单笔数峰值", frequency, why)
	s.add("cancels", "撤单频率", "笔/分钟", "任意连续 60 秒已撤回报笔数峰值", cancelFrequency, why)
	s.percent("ratio", "撤单比例", "已撤回报笔数 ÷ 报单笔数", cancels, submits, why)
	s.percent("product", "单品种集中度", "最大品种持仓手数 ÷ 总持仓手数", product, total, why)
	s.percent("symbol", "单合约集中度", "最大合约持仓手数 ÷ 总持仓手数", symbol, total, why)
	s.percent("market", "单市场集中度", "最大交易所持仓手数 ÷ 总持仓手数", market, total, why)
	s.add("pending", "未决委托", "笔", "只读投影中的未决，保持冻结", pending, why)
	s.add("abnormal", "异常委托", "笔", "只读投影中的异常", abnormal, why)
	return nil
}

func (s *riskSnapshot) metric(key string) *riskMetric {
	n := slices.IndexFunc(s.Metrics, func(m riskMetric) bool { return m.Key == key })
	if n < 0 {
		return nil
	}
	return &s.Metrics[n]
}

func (s *riskSnapshot) position(contract, side string, lots int) bool {
	for _, p := range s.Positions {
		available, err := strconv.Atoi(p.Lots)
		if err == nil && p.Contract == contract && p.Side == side && lots > 0 && lots <= available {
			return true
		}
	}
	return false
}
