package main

import (
	"context"
	"errors"
	"fmt"
	"math/big"
	"strconv"

	"github.com/jackc/pgx/v5"
)

// Rebuild the unrounded cost from the effective fills. The displayed average
// in the position view is rounded to 8 places, so it cannot be the P&L basis.
func (r *trialRun) positions(ctx context.Context, tx pgx.Tx, active map[trialPositionKey]*trialLot) error {
	start := len(r.Issues)
	rows, err := tx.Query(ctx, `SELECT account_id,market,contract,side,coalesce(currency,''),quantity::text,avg_price::text,
    ''::text,''::text,coalesce(multiplier::text,''),''::text,''::text,''::text
    FROM manager_trade_positions WHERE `+trialWindow+` ORDER BY account_id,market,contract,side,currency,multiplier`, r.window()...)
	if err != nil {
		return err
	}
	r.Positions, err = pgx.CollectRows(rows, pgx.RowToStructByPos[trialPosition])
	if err != nil {
		return err
	}
	r.Summary.Positions = len(r.Positions)
	pnl, margin := new(big.Rat), new(big.Rat)
	known := r.rounding != "" && len(active) > 0 && len(active) == len(r.Positions)
	if !known {
		r.issue("", "", "positions", "缺少完整的有效成交与持仓对应关系或本币精度")
	}
	for i := range r.Positions {
		pos := &r.Positions[i]
		key := trialPositionKey{pos.Account, pos.Contract, pos.Side}
		lot := active[key]
		if lot == nil || pos.Quantity != strconv.Itoa(lot.lots) ||
			new(big.Rat).Quo(lot.cost, big.NewRat(int64(lot.lots), 1)).FloatString(8) != pos.AvgPrice {
			r.issue(pos.Account, pos.Contract, "position", pos.Side+"仓数量或均价与有效成交不符")
			known = false
			continue
		}
		delete(active, key)
		if err := r.markPosition(ctx, tx, pos, lot); err != nil {
			return err
		}
	}
	pnlOK, marginOK := known && len(active) == 0, known && len(active) == 0
	for _, pos := range r.Positions {
		if pos.PnL == "" || pos.Currency != "CNY" {
			pnlOK = false
		} else {
			pnl.Add(pnl, rateNumber(pos.PnL))
		}
		if pos.Margin == "" || pos.Currency != "CNY" {
			marginOK = false
		} else {
			margin.Add(margin, rateNumber(pos.Margin))
		}
	}
	if pnlOK {
		r.Summary.PnL, err = moneyText(pnl, r.digits, r.rounding)
		if err != nil {
			return err
		}
	}
	if marginOK {
		r.Summary.Margin, err = moneyText(margin, r.digits, r.rounding)
		if err != nil {
			return err
		}
	}
	r.check("持仓、结算价与保证金", fmt.Sprintf("有效持仓 %d 项，损益按开仓成本至试算结算价计算，逐户逐方向按币种规则取整", len(r.Positions)), start)
	return nil
}

func (r *trialRun) markPosition(ctx context.Context, tx pgx.Tx, pos *trialPosition, lot *trialLot) error {
	var tick, multiplier, current, priceVer, lower, upper, rev string
	err := tx.QueryRow(ctx, `SELECT c.tick::text,c.multiplier::text,coalesce(p.settlement::text,''),coalesce(p.version::text,''),
    coalesce(l.lowerlimit::text,''),coalesce(l.upperlimit::text,''),
    concat_ws('/',c.code,c.version,s.version,u.version,coalesce(p.version,0),coalesce(l.version,0))
    FROM manager_ops_contract c JOIN manager_ops_product s ON s.code=c.product
    JOIN manager_ops_currency u ON s.currency=u.code
    LEFT JOIN manager_ops_price p ON p.contract=c.code AND p.day=$2
    LEFT JOIN manager_ops_rule l ON l.contract=c.code AND l.day=$2
    WHERE c.code=$1 AND c.expires>=$2 AND s.market=$3 AND s.currency=$4`, pos.Contract, r.Day, pos.Market, pos.Currency).
		Scan(&tick, &multiplier, &current, &priceVer, &lower, &upper, &rev)
	if errors.Is(err, pgx.ErrNoRows) || err == nil && (pos.Multiplier == "" || rateNumber(pos.Multiplier).Cmp(rateNumber(multiplier)) != 0) {
		r.issue(pos.Account, pos.Contract, "contract", "合约已到期或交易所、乘数、币种与成交资料不符")
		return nil
	}
	if err != nil {
		return err
	}
	r.revisions = append(r.revisions, "mark/"+rev)
	override := r.in.Kind == "correction" && r.in.Contract == pos.Contract
	if override {
		current = r.in.Price
		pos.PriceSource = "试算更正，未发布"
		r.hasPriceOverride = true
	} else if current != "" {
		pos.PriceSource = "结算价版本 " + priceVer
	}
	if current == "" {
		r.issue(pos.Account, pos.Contract, "price", "缺少当日合约结算价")
		return nil
	}
	price := rateNumber(current)
	if !new(big.Rat).Quo(price, rateNumber(tick)).IsInt() || lower != "" && (price.Cmp(rateNumber(lower)) < 0 || price.Cmp(rateNumber(upper)) > 0) {
		if override {
			return trialError("更正结算价必须符合合约最小变动价位及当日涨跌停限制")
		}
		r.issue(pos.Account, pos.Contract, "price", "当日结算价不符合最小变动价位或涨跌停限制")
		return nil
	}
	pos.Settlement = current
	in := trialRateInput(pos.Account, pos.Contract, r.Day, current, pos.Side, lot.lots)
	in.Holding = "night"
	rate, err := resolveRates(ctx, tx, in)
	var issue rateIssue
	if errors.As(err, &issue) {
		r.issue(pos.Account, pos.Contract, "rate", issue.message)
		return nil
	}
	if err != nil {
		return err
	}
	pos.MarginSource = trialRateSource(rate.Margin)
	pos.Margin = rate.Margin.Amount
	if pos.Margin == "" {
		r.issue(pos.Account, pos.Contract, "margin", pos.Side+"仓保证金缺少计价依据，"+pos.MarginSource)
	}
	if rate.Rounding == "" {
		return nil
	}
	pnl := new(big.Rat).Mul(price, big.NewRat(int64(lot.lots), 1))
	pnl.Sub(pnl, lot.cost)
	pnl.Mul(pnl, rateNumber(multiplier))
	if pos.Side == "空" {
		pnl.Neg(pnl)
	}
	pos.PnL, err = moneyText(pnl, rate.Digits, rate.Rounding)
	return err
}
