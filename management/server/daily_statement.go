package main

import (
	"context"
	"errors"
	"math/big"
	"strconv"

	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/marketwire"
)

type dailyStatement struct {
	Opening        string `json:"opening"`
	PreviousLots   string `json:"previousLots"`
	Opened         string `json:"opened"`
	CloseToday     string `json:"closeToday"`
	CloseYesterday string `json:"closeYesterday"`
	ClosingLots    string `json:"closingLots"`
	HoldingPnL     string `json:"holdingPnl"`
	ClosePnL       string `json:"closePnl"`
	Fee            string `json:"fee"`
	Margin         string `json:"margin"`
	Balance        string `json:"balance"`
	Equity         string `json:"equity"`
	Available      string `json:"available"`
	ExchangeCost   string `json:"exchangeCost"`
	CompanyIncome  string `json:"companyIncome"`
	Discount       string `json:"discount"`
	Rebate         string `json:"rebate"`
}

// Independently reconcile the bounded one-contract simulation. Every fill is
// a single lot; prior lots were already marked and must never realize that
// profit twice. Neither this check nor the owner looks up current tariff rows.
func reconcileDaily(c dailyCard, a marketwire.Settlement) (out dailyStatement, err error) {
	t := c.Terms
	bad := dailyError("交易端持仓、盈亏、费用或资金与复算不符")
	if a.PriorLots < 0 || a.PriorLots > 1_000_000_000 || a.Lots < 0 || a.Lots > 3072 ||
		a.Opened < 0 || a.Opened > a.Lots || a.CloseToday < 0 || a.CloseToday > a.Opened ||
		a.CloseYesterday < 0 || a.CloseYesterday > a.PriorLots || a.Lots != a.Opened+a.CloseToday+a.CloseYesterday ||
		a.Position != a.PriorLots+a.Opened-a.CloseToday-a.CloseYesterday || a.MarkTicks != t.MarkTicks ||
		a.PriorLots > 0 && a.PriorTicks <= 0 {
		return out, bad
	}
	str := func(v int64) string { return strconv.FormatInt(v, 10) }
	show := func(n int64) string { return minorDisplay(n, t.Digits) }
	out.PreviousLots, out.Opened, out.CloseToday, out.CloseYesterday, out.ClosingLots = str(a.PriorLots), str(a.Opened), str(a.CloseToday), str(a.CloseYesterday), str(a.Position)
	var fees, cost, income, rebate, discount big.Rat
	for _, op := range []struct {
		action string
		lots   int64
	}{{"open", a.Opened}, {"closeToday", a.CloseToday}, {"closeYesterday", a.CloseYesterday}} {
		if op.lots == 0 {
			continue
		}
		quote, e := c.Snapshot.quote(c.input(op.action, c.View.FillPrice))
		if e != nil || quote.Fee.Amount == "" {
			return out, bad
		}
		f := quote.Fee
		for _, part := range []struct {
			acc *big.Rat
			raw string
		}{{&fees, f.Amount}, {&cost, f.ExchangeCost}, {&income, f.CompanyIncome}, {&rebate, f.RebateAmount}, {&discount, f.DiscountAmount}} {
			v, ok := new(big.Rat).SetString(part.raw)
			if !ok {
				return out, bad
			}
			part.acc.Add(part.acc, v.Mul(v, big.NewRat(op.lots, 1)))
		}
	}
	if new(big.Rat).Add(&cost, &income).Cmp(&fees) != 0 || fees.FloatString(t.Digits) != show(a.Fee) {
		return out, bad
	}
	out.ExchangeCost, out.CompanyIncome, out.Discount, out.Rebate = cost.FloatString(t.Digits), income.FloatString(t.Digits), discount.FloatString(t.Digits), rebate.FloatString(t.Digits)
	out.Fee = show(a.Fee)
	m, e := c.Snapshot.marginPerLot(c.overnight(c.View.Mark))
	if e != nil {
		return out, bad
	}
	m.Mul(m, big.NewRat(a.Position, 1))
	margin, e := moneyText(m, t.Digits, t.Rounding)
	if e != nil || margin != show(a.Margin) {
		return out, bad
	}
	out.Margin = margin
	perTick := new(big.Rat).Mul(big.NewRat(t.TickCoefficient, 1), big.NewRat(t.Multiplier, 1))
	perTick.Quo(perTick, scaleMinor(t.TickScale))
	pnl := func(exit, entry, lots int64) *big.Rat {
		n := new(big.Rat).Sub(big.NewRat(exit, 1), big.NewRat(entry, 1))
		return n.Mul(n, big.NewRat(lots, 1)).Mul(n, perTick)
	}
	held := pnl(t.MarkTicks, a.PriorTicks, a.PriorLots-a.CloseYesterday)
	held.Add(held, pnl(t.MarkTicks, t.FillTicks, a.Opened-a.CloseToday))
	closed := pnl(t.FillTicks, a.PriorTicks, a.CloseYesterday)
	if held.Cmp(rateNumber(show(a.MarkPnL))) != 0 || closed.Cmp(rateNumber(show(a.ClosePnL))) != 0 {
		return out, bad
	}
	out.HoldingPnL, out.ClosePnL = show(a.MarkPnL), show(a.ClosePnL)
	out.Opening = show(a.Opening)
	balance := new(big.Rat).Add(rateNumber(out.Opening), held)
	balance.Add(balance, closed).Sub(balance, &fees)
	out.Balance, out.Equity = show(a.Balance), show(a.Balance)
	out.Available = show(a.Available)
	if balance.Cmp(rateNumber(out.Balance)) != 0 || balance.Sub(balance, rateNumber(out.Margin)).Cmp(rateNumber(out.Available)) != 0 {
		return out, bad
	}
	return out, nil
}

func verifyOwner(ctx context.Context, tx pgx.Tx, r clockRun, res marketwire.Receipt) (bill dailyStatement, err error) {
	pair, e := readDaily(ctx, tx, r)
	if e != nil {
		return bill, e
	}
	if pair.Current.Terms != res.Current || pair.Next.Terms != res.Following {
		return bill, dailyError("费率回执与登记不符")
	}
	var known bool
	if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_daily_terms WHERE market=$1 AND (day=$2::date OR following=$2::date)
 AND basis#>>'{Next,Terms,Version}'=$3)`, r.Market, res.ActiveDay, res.ActiveVersion).Scan(&known); err != nil {
		return
	}
	if !known || res.ActiveDay == r.Day && res.ActiveVersion != pair.Next.Terms.Version {
		return bill, dailyError("交易端生效版本未知")
	}
	if res.Action != "settle" && res.Action != "publish" {
		return bill, nil
	}
	a, ok := res.Settlement()
	if !ok || a.CloseToday > 0 && a.CloseYesterday != a.PriorLots {
		return bill, dailyError("交易端结算明细缺失或违反先平昨仓顺序")
	}
	// Read the last confirmed closing via the exact market date relationship.
	// A prior cutoff alone cannot serve as the next day's cash balance.
	var last dailyStatement
	var prior marketwire.Terms
	var evidence, generation string
	err = tx.QueryRow(ctx, `SELECT coalesce(c.statement,'{}'::jsonb),t.basis#>'{Current,Terms}',coalesce(c.evidence,''),coalesce(i.response->>'Generation','') FROM manager_daily_terms t
 LEFT JOIN manager_daily_closings c ON c.run=t.run LEFT JOIN manager_market_intents i ON i.nonce=c.receipt WHERE t.market=$1 AND t.following=$2::date`, r.Market, r.Day).Scan(&last, &prior, &evidence, &generation)
	switch {
	case errors.Is(err, pgx.ErrNoRows):
		if a.PriorLots != 0 || a.PriorTicks != 0 || a.Opening != res.Current.Opening || a.Segments != 1 {
			return bill, dailyError("首日开账依据不匹配")
		}
	case err != nil:
		return bill, err
	default:
		previous, valid := (marketwire.Receipt{Key: marketwire.Key{Current: prior}, Generation: generation, Evidence: evidence}).Settlement()
		if !valid || a.Segments != 2 || previous.Through != a.First-1 || prior.MarkTicks != a.PriorTicks || last.Balance != minorDisplay(a.Opening, res.Current.Digits) || last.ClosingLots != strconv.FormatInt(a.PriorLots, 10) {
			return bill, dailyError("跨日承接与昨日原始结算单不符")
		}
	}
	bill, err = reconcileDaily(pair.Current, a)
	if err != nil {
		return bill, err
	}
	if res.Action == "publish" && (r.Statement == nil || *r.Statement != bill) {
		return bill, dailyError("上场结果与已复核结算单不同")
	}
	return bill, nil
}
func postDaily(ctx context.Context, tx pgx.Tx, r clockRun, res marketwire.Receipt, bill dailyStatement) error {
	_, err := tx.Exec(ctx, `INSERT INTO manager_daily_closings(run,market,day,account_id,contract,currency,rate_version,statement,evidence,receipt,confirmed_at)
 VALUES($1::text::bigint,$2,$3::date,$4,$5,$6,$7,$8,$9,$10::text::uuid,$11)`, r.ID, r.Market, r.Day, res.Current.Account, res.Current.Contract, res.Current.Currency, res.Current.Version, bill, res.Evidence, res.Nonce, res.At)
	return err
}
