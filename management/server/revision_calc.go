package main

import (
	"math"
	"math/big"
	"strconv"

	"gtrader/manager/internal/marketwire"
)

// calculateRevision uses only the immutable execution facts and the selected
// tariff snapshot. A revised prior mark changes the basis of yesterday's lots,
// never the price at which today's synthetic trades actually executed.
func calculateRevision(card dailyCard, original marketwire.Settlement, opening, priorTicks int64) (marketwire.Settlement, dailyStatement, error) {
	t, s := card.Terms, card.Snapshot
	fail := func(reason string) (marketwire.Settlement, dailyStatement, error) {
		return marketwire.Settlement{}, dailyStatement{}, dailyError(reason)
	}
	if t.Day != s.Day || t.Account != s.Account || t.Contract != s.Contract || t.Multiplier != s.Multiplier ||
		t.Currency != s.Currency || t.Digits != s.Digits || t.Rounding != s.Rounding || t.Multiplier <= 0 ||
		t.Digits < 0 || t.Digits > 8 || t.TickScale < 0 || t.TickScale > 8 {
		return fail("结算快照与合约、账户或计价单位不符")
	}
	fill, fillErr := priceTicks(card.View.FillPrice, t)
	mark, markErr := priceTicks(card.View.Mark, t)
	if fillErr != nil || markErr != nil || fill != t.FillTicks || mark != t.MarkTicks {
		return fail("成交价或结算价与快照不符")
	}
	a := original
	a.Opening, a.PriorTicks, a.MarkTicks = opening, priorTicks, mark
	if a.PriorLots < 0 || a.PriorLots > marketwire.MaxPosition || a.Lots < 0 || a.Lots > 3072 ||
		a.Opened < 0 || a.Opened > a.Lots || a.CloseToday < 0 || a.CloseToday > a.Opened ||
		a.CloseYesterday < 0 || a.CloseYesterday > a.PriorLots || a.Lots != a.Opened+a.CloseToday+a.CloseYesterday ||
		a.Adjustment < -marketwire.MaxPosition || a.Adjustment > marketwire.MaxPosition ||
		a.Position < 0 || a.Position > marketwire.MaxPosition ||
		a.Position != a.PriorLots+a.Opened-a.CloseToday-a.CloseYesterday+a.Adjustment ||
		priorTicks < 0 || a.PriorLots > 0 && priorTicks == 0 {
		return fail("结算持仓、成交手数或昨结价不一致")
	}

	charges, err := dailyCharges(card, a)
	if err != nil {
		return marketwire.Settlement{}, dailyStatement{}, err
	}
	a.Fee = charges.fee
	// The signed movement is booked at the mark after valuing that day's
	// actual lots. It affects margin now and carried gains from tomorrow.
	// The overnight rate is an exact per-lot ratio. Round only once, after
	// multiplying by the entire remaining position, even on zero-fill days.
	margin, err := s.marginPerLot(card.overnight(card.View.Mark))
	if err != nil || margin.Sign() <= 0 || t.Numerator <= 0 || t.Denominator <= 0 ||
		new(big.Rat).Mul(margin, scaleMinor(t.Digits)).Cmp(big.NewRat(t.Numerator, t.Denominator)) != 0 {
		return fail("缺少一致的隔夜保证金依据")
	}
	text, err := moneyText(margin.Mul(margin, big.NewRat(a.Position, 1)), t.Digits, t.Rounding)
	if err != nil {
		return fail("币种取整规则不可用")
	}
	if a.Margin, err = minorValue(text, t.Digits); err != nil {
		return fail("整仓保证金超出可表示范围")
	}

	// Match the owner's signed minor-unit limits at each accounting step.
	// A large positive mark and a later deduction cannot mask overflow.
	unit := new(big.Rat).Mul(big.NewRat(t.TickCoefficient, 1), big.NewRat(t.Multiplier, 1))
	unit.Mul(unit, scaleMinor(t.Digits)).Quo(unit, scaleMinor(t.TickScale))
	if !unit.IsInt() {
		return fail("每跳金额不能精确换算为最小货币单位")
	}
	pnl := func(exit, entry, lots int64) *big.Int {
		value := new(big.Int).Mul(big.NewInt(exit-entry), big.NewInt(lots))
		return value.Mul(value, unit.Num())
	}
	held := pnl(mark, priorTicks, a.PriorLots-a.CloseYesterday)
	today := pnl(mark, fill, a.Opened-a.CloseToday)
	closed := pnl(fill, priorTicks, a.CloseYesterday)
	// Per-layer absolute amounts must fit signed 64 bits before applying
	// the sign, as in RollingAccountsV1::pnl.
	if held.BitLen() > 63 || today.BitLen() > 63 || closed.BitLen() > 63 || !held.Add(held, today).IsInt64() {
		return fail("持仓或平仓盈亏超出可表示范围")
	}
	a.MarkPnL, a.ClosePnL = held.Int64(), closed.Int64()
	balance := new(big.Int).Add(held, closed)
	if !balance.IsInt64() || !balance.Add(balance, big.NewInt(opening)).IsInt64() ||
		!balance.Sub(balance, big.NewInt(a.Fee)).IsInt64() {
		return fail("结算余额超出可表示范围")
	}
	a.Balance = balance.Int64()
	if !balance.Sub(balance, big.NewInt(a.Margin)).IsInt64() {
		return fail("结算可用资金超出可表示范围")
	}
	a.Available = balance.Int64()
	str := func(v int64) string { return strconv.FormatInt(v, 10) }
	show := func(v int64) string { return minorDisplay(v, t.Digits) }
	return a, dailyStatement{
		Opening: show(a.Opening), PreviousLots: str(a.PriorLots), Opened: str(a.Opened),
		CloseToday: str(a.CloseToday), CloseYesterday: str(a.CloseYesterday), ClosingLots: str(a.Position),
		HoldingPnL: show(a.MarkPnL), ClosePnL: show(a.ClosePnL), Fee: show(a.Fee),
		Margin: show(a.Margin), Balance: show(a.Balance), Equity: show(a.Balance), Available: show(a.Available),
		ExchangeCost: show(charges.cost), CompanyIncome: show(charges.income),
		Discount: show(charges.discount), Rebate: show(charges.rebate),
	}, nil
}

type dailyChargeTotals struct {
	fee, cost, income, discount, rebate int64
}

// Each fill is one lot. Charge the actual operation, including an explicit
// zero fee, and multiply its already-rounded minor units by the fill count.
func dailyCharges(c dailyCard, a marketwire.Settlement) (sum dailyChargeTotals, err error) {
	t := c.Terms
	for _, op := range []struct {
		action string
		lots   int64
		rate   string
	}{
		{"open", a.Opened, strconv.FormatInt(t.OpenFee, 10)},
		{"closeToday", a.CloseToday, t.CloseToday},
		{"closeYesterday", a.CloseYesterday, t.CloseYesterday},
	} {
		if op.lots == 0 {
			continue
		}
		quote, e := c.Snapshot.quote(c.input(op.action, c.View.FillPrice))
		if e != nil || quote.Fee.Amount == "" {
			return sum, dailyError("成交缺少适用的开平仓手续费依据")
		}
		f := quote.Fee
		for _, item := range []struct {
			total *int64
			raw   string
		}{{&sum.fee, f.Amount}, {&sum.cost, f.ExchangeCost}, {&sum.income, f.CompanyIncome},
			{&sum.discount, f.DiscountAmount}, {&sum.rebate, f.RebateAmount}} {
			n, e := minorValue(item.raw, t.Digits)
			if e != nil || n < 0 || n > (math.MaxInt64-*item.total)/op.lots {
				return sum, dailyError("手续费或分项金额无效或超出可表示范围")
			}
			if item.total == &sum.fee && strconv.FormatInt(n, 10) != op.rate {
				return sum, dailyError("手续费与开平仓快照不符")
			}
			*item.total += n * op.lots
		}
	}
	if sum.fee-sum.cost != sum.income {
		return sum, dailyError("手续费与交易所成本及公司净收入不符")
	}
	return sum, nil
}
