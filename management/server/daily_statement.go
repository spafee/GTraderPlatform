package main

import (
	"context"
	"errors"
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
func reconcileDaily(c dailyCard, a marketwire.Settlement) (dailyStatement, error) {
	replayed, bill, err := calculateRevision(c, a, a.Opening, a.PriorTicks)
	if err != nil {
		return dailyStatement{}, err
	}
	if replayed != a {
		return dailyStatement{}, dailyError("交易端持仓、盈亏、费用或资金与复算不符")
	}
	return bill, nil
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
	if !ok || a.Adjustment != 0 {
		return bill, dailyError("交易端日结明细缺失或含未经更正的持仓调整")
	}
	// Read the last confirmed closing via the exact market date relationship.
	// A prior cutoff alone cannot serve as the next day's cash balance.
	var last dailyStatement
	var prior marketwire.Terms
	var evidence, generation string
	var priorRevised bool
	err = tx.QueryRow(ctx, `SELECT coalesce(d.statement,'{}'::jsonb),coalesce(d.card->'Terms',t.basis#>'{Current,Terms}'),
 coalesce(d.evidence,''),coalesce(i.response->>'Generation',''),
 EXISTS(SELECT FROM manager_daily_terms pf JOIN manager_revision_entries e ON e.run=pf.run
 WHERE pf.market=$1 AND pf.day<$2::date AND e.evidence LIKE '%|adjustment=%') FROM manager_daily_terms t
 LEFT JOIN manager_effective_days d ON d.run=t.run AND d.published
 LEFT JOIN manager_market_intents i ON i.run=t.run AND i.step='settle'
 WHERE t.market=$1 AND t.following=$2::date`, r.Market, r.Day).Scan(&last, &prior, &evidence, &generation, &priorRevised)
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
			return bill, dailyError("跨日承接与昨日有效结算单不符")
		}
	}
	// A retroactive increase can arrive after several cutoffs. Even an
	// intervening V1 settlement can inherit its extra overnight lots.
	// Without any preceding adjustment the original FIFO order holds.
	if a.CloseToday > 0 && a.CloseYesterday != a.PriorLots && !priorRevised {
		return bill, dailyError("交易端结算明细违反先平昨仓顺序")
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
