package main

import (
	"context"
	"errors"
	"fmt"
	"math/big"
	"strconv"

	"github.com/jackc/pgx/v5"
)

type trialRun struct {
	in trialInput
	trialStatement
	members          []string
	markets          []string
	revisions        []string
	digits           int
	rounding         string
	hasPriceOverride bool
}

func (r *trialRun) issue(account, contract, code, note string) {
	r.Issues = append(r.Issues, trialIssue{account, contract, code, note})
}
func (r *trialRun) check(name, detail string, previous int) {
	status := "ok"
	if len(r.Issues) > previous {
		status = "blocked"
	}
	r.Checks = append(r.Checks, trialCheck{name, status, detail})
}

func calculateTrial(ctx context.Context, tx pgx.Tx, user principal, in trialInput) (trialRun, string, error) {
	r := trialRun{in: in, markets: []string{}, trialStatement: trialStatement{
		Day: in.Day, Source: "simulation", Scope: in.Scope, Target: in.Target, Frozen: true,
		Fills: []trialFill{}, Positions: []trialPosition{}, Books: []trialBook{}, Issues: []trialIssue{},
	}}
	if err := in.validate(user); err != nil {
		return r, "", err
	}
	if err := r.scope(ctx, tx, user); err != nil {
		return r, "", err
	}
	if err := r.orders(ctx, tx); err != nil {
		return r, "", err
	}
	if err := r.valuePositions(ctx, tx); err != nil {
		return r, "", err
	}
	if in.Kind == "correction" && !r.hasPriceOverride {
		return r, "", trialError("只能更正本批次中有样本持仓的合约")
	}
	if err := r.books(ctx, tx); err != nil {
		return r, "", err
	}
	r.issue("", "", "authority", "管理样本不含平台共享权威截止与独立回执，正式结算保持冻结")
	r.check("正式结算", "仅归档试算，不记账、不解冻或切日", len(r.Issues)-1)
	r.Summary.Issues = len(r.Issues)
	// Include source revisions even when a revised record has the same amount.
	digest, err := fundDigest(in, r.trialStatement, r.members, r.revisions)
	return r, digest, err
}

// Whole groups and markets never degrade into a partial set of authorized
// accounts. Keep missing accounts in the result as explicit coverage gaps.
func (r *trialRun) scope(ctx context.Context, tx pgx.Tx, p principal) error {
	rows, err := tx.Query(ctx, `SELECT a.id,a.version::text,coalesce(c.cutoff::text,''),
      coalesce(to_char(c.as_of AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"'),''),
      coalesce(c.complete,false)
      FROM manager_accounts a LEFT JOIN manager_trade_cuts c
          ON c.account_id=a.id AND c.source='simulation' AND c.day=$4
      WHERE `+accountScopeSQL+` AND ($5::text<>'account' OR a.id=$6) AND ($5<>'group' OR a.group_name=$6)
      ORDER BY a.id LIMIT 201`, append(p.scopeArgs(), r.Day, r.Scope, r.Target)...)
	if err != nil {
		return err
	}
	defer rows.Close()
	first := true
	for rows.Next() {
		var id, version, cut, at string
		var complete bool
		if err := rows.Scan(&id, &version, &cut, &at, &complete); err != nil {
			return err
		}
		r.members = append(r.members, id)
		r.revisions = append(r.revisions, "account/"+id+"/"+version+"/"+cut+"/"+at)
		if cut == "" {
			r.issue(id, "", "coverage", "当日未取得该账户的管理端交易样本")
			continue
		}
		if first {
			r.Cutoff, r.AsOf = cut, at
			first = false
		} else if r.Cutoff != cut || r.AsOf != at {
			r.Cutoff, r.AsOf = "", ""
			r.issue(id, "", "cutoff", "交易样本截止不一致")
		}
		if !complete {
			r.issue(id, "", "partial", "仅含局部开仓样本，缺少完整账户和跨日持仓证明")
		}
	}
	if err := rows.Err(); err != nil {
		return err
	}
	r.Summary.Accounts = len(r.members)
	if len(r.members) == 0 {
		return pgx.ErrNoRows
	}
	if len(r.members) > 200 {
		return trialError("单次试算限 200 户，请缩小范围")
	}
	r.check("范围与截止", fmt.Sprintf("范围内 %d 户，按账户和交易日核对采样截止", len(r.members)), 0)
	start := len(r.Issues)
	// Regulatory market membership comes from exchange.region; the market
	// field on a trade is an exchange code, never a country/region ID.
	rows, err = tx.Query(ctx, `WITH observed AS (
        SELECT market FROM manager_trade_order_facts WHERE source='simulation' AND day=$1 AND account_id=ANY($4::text[])
        UNION SELECT market FROM manager_trade_counter_facts WHERE source='simulation' AND day=$1 AND account_id=ANY($4::text[])
    ) SELECT coalesce(e.code,o.market),coalesce(e.version::text,''),coalesce(z.version::text,''),coalesce(d.version::text,''),
        coalesce(d.state,''),coalesce(d.daytype,'')
        FROM manager_ops_exchange e FULL JOIN observed o ON o.market=e.code
        LEFT JOIN manager_ops_region z ON z.code=e.region
        LEFT JOIN manager_ops_calendar d ON d.market=e.code AND d.day=$1
        WHERE CASE $2::text WHEN 'market' THEN e.region=$3 AND e.region<>'UNKNOWN'
              WHEN 'exchange' THEN e.code=$3 WHEN 'system' THEN true
              ELSE o.market IS NOT NULL END
        ORDER BY coalesce(e.code,o.market)`, r.Day, r.Scope, r.Target, r.members)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var code, exchange, region, version, state, kind string
		if err := rows.Scan(&code, &exchange, &region, &version, &state, &kind); err != nil {
			return err
		}
		r.markets = append(r.markets, code)
		r.revisions = append(r.revisions, "calendar/"+code+"/"+exchange+"/"+region+"/"+version+"/"+kind)
		if exchange == "" || region == "" {
			r.issue("", "", "exchange", code+" 缺少交易所或监管市场映射")
		}
		if state != "open" {
			r.issue("", "", "calendar", code+" 当日日历缺失或休市")
		}
	}
	if err := rows.Err(); err != nil {
		return err
	}
	if len(r.markets) == 0 {
		if r.Scope == "market" || r.Scope == "exchange" {
			return pgx.ErrNoRows
		}
		r.issue("", "", "calendar", "无可关联的交易所日历")
	}
	r.check("交易日历", fmt.Sprintf("核对 %d 家交易所", len(r.markets)), start)
	return nil
}

const trialWindow = `source='simulation' AND day=$1 AND account_id=ANY($2::text[]) AND market=ANY($3::text[])`

func (r *trialRun) window() []any { return []any{r.Day, r.members, r.markets} }

func (r *trialRun) orders(ctx context.Context, tx pgx.Tx) error {
	start := len(r.Issues)
	rows, err := tx.Query(ctx, `SELECT account_id,contract,order_id,status,reason,quantity,filled,canceled,
        jsonb_build_array(market,contract,side,price,venue,product,multiplier,currency,extract(epoch from at))::text
        FROM manager_trade_orders WHERE `+trialWindow+` ORDER BY account_id,order_id`, r.window()...)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var id, contract, order, state, note, facts string
		var quantity, filled, canceled int64
		if err := rows.Scan(&id, &contract, &order, &state, &note, &quantity, &filled, &canceled, &facts); err != nil {
			return err
		}
		r.Summary.Orders++
		r.revisions = append(r.revisions, fmt.Sprintf("order/%s/%s/%s/%d/%d/%d/%s", id, order, state, quantity, filled, canceled, facts))
		switch state {
		case "pending":
			r.Summary.Pending++
			r.issue(id, contract, state, order+" 未决，"+note)
		case "abnormal":
			r.Summary.Abnormal++
			r.issue(id, contract, state, order+" 异常，"+note)
		case "filled", "canceled":
			if quantity != filled+canceled {
				r.Summary.Abnormal++
				r.issue(id, contract, "quantity", order+" 委托与有效成交、已撤数量不符")
			}
		}
	}
	if err := rows.Err(); err != nil {
		return err
	}
	if r.Summary.Orders == 0 {
		r.issue("", "", "orders", "该范围没有当日委托样本，不能推定无未决")
	}
	r.check("委托与未决", fmt.Sprintf("委托 %d 笔，未决 %d 笔，异常 %d 笔", r.Summary.Orders, r.Summary.Pending, r.Summary.Abnormal), start)
	start = len(r.Issues)
	rows, err = tx.Query(ctx, `SELECT account_id,contract,fill_id,status,reason,coalesce(quantity::text,''),coalesce(price::text,''),
        coalesce(counter_quantity::text,''),coalesce(counter_price::text,'')
        FROM manager_trade_reconciliation WHERE `+trialWindow+` ORDER BY account_id,fill_id`, r.window()...)
	if err != nil {
		return err
	}
	defer rows.Close()
	n := 0
	for rows.Next() {
		var id, contract, fill, state, note, lots, price, otherLots, otherPrice string
		if err := rows.Scan(&id, &contract, &fill, &state, &note, &lots, &price, &otherLots, &otherPrice); err != nil {
			return err
		}
		n++
		r.revisions = append(r.revisions, "counter/"+id+"/"+fill+"/"+state+"/"+lots+"/"+price+"/"+otherLots+"/"+otherPrice)
		if state != "matched" {
			r.Summary.Differences++
			fmtPair := func(q, p string) string {
				if q == "" {
					return "缺失"
				}
				if p == "" {
					return q + " 手，无有效价"
				}
				return q + " 手 × " + p
			}
			r.issue(id, contract, state, fill+" "+note+"，内部 "+fmtPair(lots, price)+"，柜台 "+fmtPair(otherLots, otherPrice))
		}
	}
	if err := rows.Err(); err != nil {
		return err
	}
	if n == 0 {
		r.issue("", "", "counter", "缺少可核对的柜台成交记录")
	}
	r.check("成交对账", fmt.Sprintf("内外部对照 %d 笔，差异 %d 笔", n, r.Summary.Differences), start)
	return nil
}

type trialLot struct {
	lots int
	cost *big.Rat
}
type trialPositionKey struct{ account, contract, side string }

func trialRateInput(account, contract, day, price, side string, lots int) rateTrial {
	direction := "long"
	if side == "卖开" || side == "空" {
		direction = "short"
	}
	return rateTrial{Account: account, Contract: contract, Day: day, Price: price, Lots: lots, Side: direction,
		Hedge: "spec", Holding: "day", Event: "normal", Action: "open", Mode: "single"}
}
func trialRateSource(q rateQuote) string {
	if q.Missing != "" {
		return q.Missing
	}
	var text string
	if q.Floor != nil {
		text = "交易所批次 " + q.Floor.Batch
	}
	if q.Company != nil {
		text += "，公司批次 " + q.Company.Batch
		switch q.Company.Rule.Scope {
		case "master":
			text += "（主账户）"
		case "counter":
			text += "（柜台账户）"
		}
	}
	return text
}

func (r *trialRun) valuePositions(ctx context.Context, tx pgx.Tx) error {
	start := len(r.Issues)
	var err error
	r.digits, r.rounding, err = currencyRule(ctx, tx, "CNY")
	if err == errCurrencyRule {
		r.issue("", "", "currency", "人民币精度或取整规则缺失")
	} else if err != nil {
		return err
	}
	rows, err := tx.Query(ctx, `SELECT account_id,order_id,fill_id,market,contract,side,status,raw_quantity::text,raw_price::text,
         quantity::text,coalesce(price::text,''),coalesce(currency,''),''::text,
         CASE WHEN EXISTS(SELECT FROM manager_ops_contract c JOIN manager_ops_product p ON c.product=p.code
             WHERE c.code=f.contract AND p.code=f.product AND c.expires>=f.day AND p.currency=f.currency
               AND p.market=f.market AND c.multiplier=f.multiplier) THEN '' ELSE '合约资料与成交快照不符' END
         FROM manager_trade_fills f WHERE `+
		trialWindow+` ORDER BY account_id,contract,at,fill_id LIMIT 5001`, r.window()...)
	if err != nil {
		return err
	}
	r.Fills, err = pgx.CollectRows(rows, pgx.RowToStructByPos[trialFill])
	if err != nil {
		return err
	}
	if len(r.Fills) > 5000 {
		return trialError("单次试算限 5000 笔成交，请缩小范围")
	}
	r.Summary.Fills = len(r.Fills)
	active := map[trialPositionKey]*trialLot{}
	fee := new(big.Rat)
	feeKnown := r.rounding != ""
	total := 0
	var volume trialFeeVolume
	for i := range r.Fills {
		f := &r.Fills[i]
		if f.Quantity == "0" {
			continue
		}
		lots, err := strconv.Atoi(f.Quantity)
		if err != nil {
			return err
		}
		total += lots
		direction := "多"
		if f.Side == "卖开" {
			direction = "空"
		}
		key := trialPositionKey{f.Account, f.Contract, direction}
		if active[key] == nil {
			active[key] = &trialLot{cost: new(big.Rat)}
		}
		a := active[key]
		a.lots += lots
		a.cost.Add(a.cost, new(big.Rat).Mul(rateNumber(f.Price), big.NewRat(int64(lots), 1)))
		// Volume is shared across directions on an account and contract.
		// Fills are in execution order, already corrected and without reversals.
		if volume.account != f.Account || volume.contract != f.Contract {
			volume = trialFeeVolume{account: f.Account, contract: f.Contract}
		}
		prior := volume.today
		volume.today += lots
		if f.FeeSource != "" {
			volume.invalid = true
			feeKnown = false
			r.issue(f.Account, f.Contract, "fee", f.FillID+" "+f.FeeSource)
			continue
		}
		in := trialRateInput(f.Account, f.Contract, r.Day, f.Price, f.Side, lots)
		rate, err := r.quoteFill(ctx, tx, &volume, in, prior)
		var problem rateIssue
		if errors.As(err, &problem) {
			feeKnown = false
			f.FeeSource = problem.message
			r.issue(f.Account, f.Contract, "fee", f.FillID+" "+problem.message)
			continue
		}
		if err != nil {
			return err
		}
		f.FeeSource = trialRateSource(rate.Fee)
		for _, src := range []*rateSource{rate.Fee.Floor, rate.Fee.Company} {
			if src != nil && len(src.Rule.Tiers) > 0 {
				period := "本笔"
				switch src.Rule.TierBasis {
				case "day":
					period = "当日样本累计"
				case "month":
					period = "本月累计"
				}
				f.FeeSource += fmt.Sprintf("，批次 %s %s %d 手", src.Batch, period, src.TierLots)
			}
		}
		f.Fee = rate.Fee.Amount
		if f.Fee == "" || f.Currency != "CNY" {
			feeKnown = false
			r.issue(f.Account, f.Contract, "fee", f.FillID+" 手续费缺少可用的人民币计价依据，"+f.FeeSource)
		} else {
			fee.Add(fee, rateNumber(f.Fee))
		}
	}
	if total > 0 {
		r.Summary.Quantity = strconv.Itoa(total)
		if feeKnown {
			r.Summary.Fee, err = moneyText(fee, r.digits, r.rounding)
			if err != nil {
				return err
			}
		}
	} else {
		r.issue("", "", "fills", "范围内没有有效成交，不能推定持仓与费用为零")
	}
	r.check("有效成交与手续费", fmt.Sprintf("原始成交 %d 笔，有效开仓 %d 手，按单腿、投机、日内普通开仓试算", len(r.Fills), total), start)
	return r.positions(ctx, tx, active)
}
