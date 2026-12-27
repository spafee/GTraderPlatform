package main

import (
	"math"
	"math/big"
	"strconv"

	"gtrader/manager/internal/marketwire"
)

// A corrected closing price can change the exact per-lot reserve. The
// owner requires a distinct approved version for any change to DayEnd.
// Keep the original intraday terms intact and derive only the closing card.
func (c *dailyCard) bindSettlementBasis() error {
	t := c.Terms
	h, err := fundDigest("settlement-basis-v1", c.Snapshot, t)
	if err != nil {
		return err
	}
	n, err := strconv.ParseUint(h[:15], 16, 64)
	if err != nil {
		return err
	}
	c.SettlementBasis = true
	c.Terms.Version = strconv.FormatUint(n+(1<<60)+1, 10)
	c.View.Version = c.Terms.Version
	return nil
}

// Rebuild from the archived rules, never the live tariff tables. Checking the
// stored card against its own version also catches a relabelled mark or fee.
func intactRevisionCard(c dailyCard) bool {
	t := c.Terms
	if t.Digits < 0 || t.Digits > 8 || t.TickScale < 0 || t.TickScale > 8 ||
		t.Opening <= 0 || t.Multiplier <= 0 || t.Digits != c.Snapshot.Digits {
		return false
	}
	rebuilt, err := newDailyCard(c.Snapshot, c.View.FillPrice, t.TickCoefficient, t.TickScale, t.Opening)
	if err != nil || rebuilt.mark(c.View.Mark, c.View.PriceRevision) != nil {
		return false
	}
	if c.SettlementBasis && rebuilt.bindSettlementBasis() != nil {
		return false
	}
	return rebuilt.Terms == t && rebuilt.View == c.View
}

// The simulator seals one segment on the first day. Every subsequent day
// includes the post-cutoff tail followed by the segment opened at rollover.
func intactRevisionSource(src revisionSource) bool {
	c, a, current := src.Card, src.Bill, src.Current
	t := c.Terms
	adjustment, valid := revisionAdjustment(current.Adjustment)
	if !valid || !opsDate(current.Day) || !opsDate(src.Next) || src.Next <= current.Day ||
		current.Day != t.Day || current.RateVersion != t.Version || current.Mark != c.View.Mark ||
		current.Account != t.Account || current.Contract != t.Contract || current.Currency != t.Currency ||
		a.First <= 0 || a.Through < a.First || a.Through-a.First != a.Segments-1 ||
		a.CloseToday > 0 && a.CloseYesterday != a.PriorLots && !src.PriorRevised ||
		adjustment != a.Adjustment {
		return false
	}
	switch a.Segments {
	case 1:
		if a.PriorLots != 0 || a.PriorTicks != 0 || a.Opening != t.Opening {
			return false
		}
	case 2:
		if a.PriorTicks <= 0 {
			return false
		}
	default:
		return false
	}
	if a.Lots > 1536*a.Segments || !intactRevisionCard(c) {
		return false
	}
	bill, err := reconcileDaily(c, a)
	return err == nil && bill == current.Statement
}

// Reprice the first day only. Validate the original chain separately from
// carrying corrected balances and marks through the later, unchanged trades.
// A partial history cannot produce a candidate eligible for publication.
func reviseChain(source []revisionSource, first dailyCard, adjustment int64) ([]revisionRow, []marketwire.RevisionDay, error) {
	if len(source) == 0 || len(source) > marketwire.MaxRevisionDays {
		return nil, nil, dailyError("缺少可追溯的连续结算单或已超出交易端保留范围")
	}
	old, proposed := source[0].Card.Terms, first.Terms
	if !old.SameInstrument(proposed) || proposed.Day != old.Day || proposed.FillTicks != old.FillTicks ||
		first.Snapshot.rateContract != source[0].Card.Snapshot.rateContract || !intactRevisionCard(first) {
		return nil, nil, dailyError("更正不能改动原交易日、账户、合约、实际成交价或计价单位")
	}
	if adjustment < -marketwire.MaxPosition || adjustment > marketwire.MaxPosition {
		return nil, nil, dailyError("持仓调整量超出允许范围")
	}
	if proposed.MarkTicks == old.MarkTicks && proposed.Version == old.Version && adjustment == 0 {
		return nil, nil, dailyError("结算价、费率版本和持仓均未变化")
	}
	rows := make([]revisionRow, len(source))
	days := make([]marketwire.RevisionDay, len(source))
	opening, priorTicks := source[0].Bill.Opening, source[0].Bill.PriorTicks
	for i, src := range source {
		c, before, a := src.Card, src.Current, src.Bill
		version, err := strconv.ParseInt(before.Version, 10, 64)
		if err != nil || version <= 0 || version == math.MaxInt64 || strconv.FormatInt(version, 10) != before.Version ||
			!intactRevisionSource(src) || !old.SameInstrument(c.Terms) || c.Snapshot.rateContract != first.Snapshot.rateContract {
			return nil, nil, dailyError(before.Day + " 原结算单、费率或成交记录校验失败")
		}
		var change int64
		if i == 0 {
			c = first
			change = adjustment
			a.Adjustment += change
		} else {
			prev := source[i-1]
			if !prev.Current.Published || prev.Next != before.Day || a.Segments != 2 ||
				a.First-1 != prev.Bill.Through || a.Opening != prev.Bill.Balance ||
				a.PriorLots != prev.Bill.Position || a.PriorTicks != prev.Bill.MarkTicks {
				return nil, nil, dailyError(before.Day + " 与上期的日期、成交段、资金或持仓衔接不一致")
			}
			a.PriorLots = days[i-1].Bill.Position
		}
		// Keep the original close offsets, even when the correction carries
		// extra yesterday lots into a day that recorded intraday closes.
		if a.PriorLots < a.CloseYesterday {
			return nil, nil, dailyError(before.Day + " 更正导致昨仓不足以覆盖实际平昨成交")
		}
		a.Position = a.PriorLots + a.Opened - a.CloseToday - a.CloseYesterday + a.Adjustment
		if a.Adjustment < -marketwire.MaxPosition || a.Adjustment > marketwire.MaxPosition || a.Position < 0 || a.Position > marketwire.MaxPosition {
			return nil, nil, dailyError(before.Day + " 更正后持仓为负或超出允许范围")
		}
		next, statement, err := calculateRevision(c, a, opening, priorTicks)
		if err != nil {
			return nil, nil, err
		}
		after := before
		after.Adjustment = strconv.FormatInt(a.Adjustment, 10)
		after.Version, after.Revision = strconv.FormatInt(version+1, 10), ""
		after.Mark, after.RateVersion = c.View.Mark, c.Terms.Version
		after.Statement, after.Published = statement, true
		rows[i] = revisionRow{Day: before.Day, Before: before, After: after,
			Delta: revisionDelta(before.Statement, statement, c.Terms.Digits)}
		days[i] = marketwire.RevisionDay{Delta: change, Terms: c.Terms, PreviousVersion: before.RateVersion, Bill: next}
		opening, priorTicks = next.Balance, next.MarkTicks
	}
	return rows, days, nil
}

// Both statements have already been verified. Their difference can exceed
// the signed minor-unit range even if each original value fits individually.
func revisionDelta(a, b dailyStatement, digits int) dailyStatement {
	diff := func(x, y string) string {
		return new(big.Rat).Sub(rateNumber(y), rateNumber(x)).FloatString(digits)
	}
	lots := func(x, y string) string {
		return new(big.Rat).Sub(rateNumber(y), rateNumber(x)).FloatString(0)
	}
	return dailyStatement{
		PreviousLots: lots(a.PreviousLots, b.PreviousLots), Opened: "0", CloseToday: "0", CloseYesterday: "0", ClosingLots: lots(a.ClosingLots, b.ClosingLots),
		Opening: diff(a.Opening, b.Opening), HoldingPnL: diff(a.HoldingPnL, b.HoldingPnL),
		ClosePnL: diff(a.ClosePnL, b.ClosePnL), Fee: diff(a.Fee, b.Fee),
		Margin: diff(a.Margin, b.Margin), Balance: diff(a.Balance, b.Balance),
		Equity: diff(a.Equity, b.Equity), Available: diff(a.Available, b.Available),
		ExchangeCost: diff(a.ExchangeCost, b.ExchangeCost), CompanyIncome: diff(a.CompanyIncome, b.CompanyIncome),
		Discount: diff(a.Discount, b.Discount), Rebate: diff(a.Rebate, b.Rebate),
	}
}
