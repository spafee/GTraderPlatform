package main

import (
	"math/big"
	"slices"
	"strings"
)

// Prior volumes are JSON numbers, so also require exact representation in
// the management client. Lots in a single execution retain their own limit.
const maxRateVolume int64 = (1 << 53) - 1

func (in rateTrial) tierLots(basis string) (int, string) {
	switch basis {
	case "day":
		if in.PriorDayLots == nil {
			return 0, "缺少本笔前的当日累计成交手数"
		}
		return *in.PriorDayLots + in.Lots, ""
	case "month":
		if in.PriorMonthLots == nil {
			return 0, "月初至本笔前的成交覆盖不完整，无法确认累计手数"
		}
		return *in.PriorMonthLots + in.Lots, ""
	default:
		return in.Lots, ""
	}
}

// rateBase selects the highest reached tier for the whole execution.
// Only the marginal fill is billed even for a day/month quantity tier.
func rateBase(c rateCandidate, in rateTrial, notional *big.Rat) (*rateSource, *big.Rat, string, error) {
	r := c.Rule
	if err := r.validate(); err != nil {
		return nil, nil, "", err
	}
	n, missing := in.tierLots(r.TierBasis)
	if missing != "" {
		return nil, nil, missing, nil
	}
	c.Rule.Tiers = slices.Clone(r.Tiers)
	src := &rateSource{rateCandidate: c, Percent: r.Percent, Fixed: r.Fixed, TierLots: n}
	for _, tier := range r.Tiers {
		if n < tier.Lots {
			break
		}
		src.Percent, src.Fixed, src.Tier = tier.Percent, tier.Fixed, tier.Lots
	}
	value := new(big.Rat).Mul(notional, rateNumber(src.Percent))
	value.Quo(value, big.NewRat(100, 1))
	value.Add(value, new(big.Rat).Mul(rateNumber(src.Fixed), big.NewRat(int64(in.Lots), 1)))
	if min := rateNumber(r.Minimum); value.Cmp(min) < 0 {
		value = min
	}
	return src, value, "", nil
}

func rateTarget(src *rateSource, base, floor *big.Rat) *big.Rat {
	if src == nil {
		return new(big.Rat).Set(floor)
	}
	switch src.Rule.pricing() {
	case "follow":
		return new(big.Rat).Set(floor)
	case "add":
		return new(big.Rat).Add(floor, base)
	case "multiple":
		return new(big.Rat).Mul(floor, rateNumber(src.Rule.Factor))
	default:
		return base
	}
}

func reduceRate(value *big.Rat, pct string) *big.Rat {
	factor := new(big.Rat).Sub(big.NewRat(100, 1), rateNumber(pct))
	return factor.Mul(factor, value).Quo(factor, big.NewRat(100, 1))
}

// All adjustments act on the company part only. Stage totals are rounded
// independently from exact rationals; display each delta as their difference
// so that cost + net income and all discounts reconcile even at half a cent.
func (q *rateQuote) feeBreakdown(gross, floor *big.Rat, digits int, rounding string) (*big.Rat, error) {
	extra := new(big.Rat).Sub(gross, floor)
	afterDiscount, afterRebate := extra, extra
	if q.Company != nil {
		afterDiscount = reduceRate(extra, q.Company.Rule.Discount)
		afterRebate = reduceRate(afterDiscount, q.Company.Rule.Rebate)
	}
	postDiscount := new(big.Rat).Add(floor, afterDiscount)
	net := new(big.Rat).Add(floor, afterRebate)
	stages := [3]string{}
	for i, total := range []*big.Rat{gross, postDiscount, net} {
		text, err := moneyText(total, digits, rounding)
		if err != nil {
			return nil, err
		}
		stages[i] = text
	}
	q.Amount = stages[2]
	q.ExchangeCost = q.Floor.Amount
	for _, delta := range []struct {
		from, to string
		value    *string
	}{
		{stages[0], stages[1], &q.DiscountAmount},
		{stages[1], stages[2], &q.RebateAmount},
		{stages[2], q.ExchangeCost, &q.CompanyIncome},
	} {
		amount, err := moneyText(new(big.Rat).Sub(rateNumber(delta.from), rateNumber(delta.to)), digits, rounding)
		if err != nil {
			return nil, err
		}
		*delta.value = amount
	}
	if q.Company != nil {
		q.Company.Amount = q.CompanyIncome
	}
	return net, nil
}

func quoteRate(rules []rateCandidate, in rateTrial, kind string, value *big.Rat, digits int, rounding string) (rateQuote, *big.Rat, error) {
	q := rateQuote{Side: in.Side, Notional: strings.TrimRight(strings.TrimRight(value.FloatString(8), "0"), ".")}
	floor := ratePick(rules, in, kind, true)
	if floor == nil {
		q.Missing = "缺少此币种、模式及条件下已复核的交易所底线"
		return q, nil, nil
	}
	var exchange, base *big.Rat
	var err error
	q.Floor, exchange, q.Missing, err = rateBase(*floor, in, value)
	if err != nil || q.Missing != "" {
		return q, nil, err
	}
	q.Floor.Amount, err = moneyText(exchange, digits, rounding)
	if err != nil {
		return q, nil, err
	}
	if company := ratePick(rules, in, kind, false); company != nil {
		q.Company, base, q.Missing, err = rateBase(*company, in, value)
		if err != nil || q.Missing != "" {
			return q, nil, err
		}
	}
	target := rateTarget(q.Company, base, exchange)
	if kind == "margin" && q.Company != nil {
		q.Company.Amount, err = moneyText(target, digits, rounding)
		if err != nil {
			return q, nil, err
		}
	}
	if target.Cmp(exchange) < 0 {
		target = exchange
	}
	if kind == "fee" {
		net, err := q.feeBreakdown(target, exchange, digits, rounding)
		return q, net, err
	}
	q.Amount, err = moneyText(target, digits, rounding)
	return q, target, err
}
