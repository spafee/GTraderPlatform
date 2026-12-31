package main

import (
	"context"
	"errors"
	"math/big"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type reconcileView struct {
	Statements  []string           `json:"statements,omitempty"`
	Authors     []string           `json:"authors,omitempty"`
	Split       counterTotals      `json:"split,omitempty"`
	Account     string             `json:"account"`
	Name        string             `json:"name"`
	Group       string             `json:"group"`
	Version     int64              `json:"version"`
	Day         string             `json:"day"`
	Previous    string             `json:"previous"`
	Cutoff      string             `json:"cutoff"`
	Counter     string             `json:"counter"`
	External    string             `json:"external"`
	Unavailable string             `json:"unavailable"`
	Items       []reconcileBalance `json:"items"`
	TotalEquity string             `json:"totalEquity"`
	TotalFX     string             `json:"totalFx"`
}

type reconcileBalance struct {
	Currency     string            `json:"currency"`
	Fields       map[string]string `json:"fields"`
	Version      int64             `json:"version"`
	UpdatedAt    time.Time         `json:"updatedAt"`
	Opening      *string           `json:"opening"`
	Rate         *string           `json:"rate"`
	Prior        *string           `json:"prior"`
	RateVersion  *int              `json:"rateVersion"`
	PriorVersion *int              `json:"priorVersion"`
	BaseEquity   string            `json:"baseEquity"`
	BaseBalance  string            `json:"baseBalance"`
	FX           string            `json:"fx"`
	Missing      string            `json:"missing"`
}

func reconcileNumber(value string) *big.Rat {
	n, _ := new(big.Rat).SetString(value)
	return n
}

// Translate cash and equity at the same day's direct settlement quote.
// Opening cash is the only exposure being revalued; intraday trades and
// transfers are not silently treated as opening positions.
func (v *reconcileView) translate(digits int, rounding string) error {
	total := new(big.Rat)
	gain := new(big.Rat)
	complete, allFX, foreign := true, true, false
	for i := range v.Items {
		row := &v.Items[i]
		rate := big.NewRat(1, 1)
		if row.Currency != "CNY" {
			foreign = true
			if row.Rate == nil {
				row.Missing = "缺少当日对人民币结算汇率"
				complete, allFX = false, false
				continue
			}
			rate = reconcileNumber(*row.Rate)
			switch {
			case row.Opening == nil:
				row.Missing = "缺少开账现金余额"
			case row.Prior == nil:
				row.Missing = "缺少前一自然日结算汇率"
			default:
				change := new(big.Rat).Sub(rate, reconcileNumber(*row.Prior))
				change.Mul(change, reconcileNumber(*row.Opening))
				text, err := moneyText(change, digits, rounding)
				if err != nil {
					return err
				}
				row.FX = text
				gain.Add(gain, change)
			}
			if row.FX == "" {
				allFX = false
			}
		}
		cash := new(big.Rat).Mul(reconcileNumber(row.Fields["balance"]), rate)
		equity := new(big.Rat).Mul(reconcileNumber(row.Fields["equity"]), rate)
		var err error
		if row.BaseBalance, err = moneyText(cash, digits, rounding); err != nil {
			return err
		}
		if row.BaseEquity, err = moneyText(equity, digits, rounding); err != nil {
			return err
		}
		total.Add(total, equity)
	}
	var err error
	if complete && len(v.Items) > 0 {
		if v.TotalEquity, err = moneyText(total, digits, rounding); err != nil {
			return err
		}
	}
	if allFX && foreign {
		v.TotalFX, err = moneyText(gain, digits, rounding)
	}
	return err
}

func reconcileBook(ctx context.Context, tx pgx.Tx, user principal, account string, lock bool) (reconcileView, error) {
	v := reconcileView{Account: account, Day: tradeDay, Items: []reconcileBalance{}}
	day, err := time.Parse(time.DateOnly, tradeDay)
	if err != nil {
		return v, err
	}
	v.Previous = day.AddDate(0, 0, -1).Format(time.DateOnly)
	if !idPattern.MatchString(account) {
		return v, reconcileBad("请指定完整账户编号")
	}
	sql := "SELECT name,group_name,version FROM manager_accounts WHERE id=$1"
	if lock {
		sql += " FOR SHARE"
	}
	err = tx.QueryRow(ctx, sql, account).Scan(&v.Name, &v.Group, &v.Version)
	if errors.Is(err, pgx.ErrNoRows) || err == nil && !user.includesAccount(account, v.Group) {
		return v, reconcileIssue{404, "账户不可用"}
	}
	if err != nil {
		return v, err
	}
	// An account-level balance carries no allocation to individual terminals.
	// Comparing it to one of multiple external books would invent an allocation.
	var bindings int
	var ambiguous bool
	err = tx.QueryRow(ctx, `SELECT count(*),coalesce(min(c.counter),''),coalesce(min(c.external),''),
  coalesce(bool_or(EXISTS(SELECT FROM manager_account_counters x WHERE x.counter=c.counter AND x.external=c.external AND x.account_id<>c.account_id)),false)
 FROM manager_account_counters c WHERE c.account_id=$1`, account).Scan(&bindings, &v.Counter, &v.External, &ambiguous)
	if err != nil {
		return v, err
	}
	if bindings == 0 {
		v.Unavailable = "未绑定柜台账户，请先维护账户关系"
	}
	if bindings > 1 || ambiguous {
		v.Counter, v.External = "", ""
		v.Unavailable = "柜台映射非一对一，缺少独立分账依据"
	}
	if err := v.splitBook(ctx, tx); err != nil {
		return v, err
	}
	sql = `SELECT b.currency,b.version,b.updated_at,b.opening_balance::text,b.day=$2::text::date,
  jsonb_build_object('balance',b.balance::text,'equity',b.equity::text,'margin',b.margin::text,
  'frozenMargin',b.frozen_margin::text,'frozenFee',b.frozen_fee::text,'held',b.held::text,
  'available',b.available::text,'fee',b.fee::text),
  fx.rate::text,fx.version,prior.rate::text,prior.version
 FROM manager_fund_balances b
 LEFT JOIN manager_ops_fx fx ON fx.base=b.currency AND fx.quote='CNY' AND fx.basis='settlement' AND fx.day=$2::text::date
 LEFT JOIN manager_ops_fx prior ON prior.base=b.currency AND prior.quote='CNY' AND prior.basis='settlement' AND prior.day=$2::text::date - 1
 WHERE b.account_id=$1 ORDER BY b.currency`
	if lock {
		sql += " FOR SHARE OF b"
	}
	rows, err := tx.Query(ctx, sql, account, tradeDay)
	if err != nil {
		return v, err
	}
	defer rows.Close()
	var cutoff time.Time
	invalidDay := false
	for rows.Next() {
		var row reconcileBalance
		var current bool
		err = rows.Scan(&row.Currency, &row.Version, &row.UpdatedAt, &row.Opening, &current, &row.Fields, &row.Rate, &row.RateVersion, &row.Prior, &row.PriorVersion)
		if err != nil {
			return v, err
		}
		if !current {
			invalidDay = true
			continue
		}
		if row.UpdatedAt.After(cutoff) {
			cutoff = row.UpdatedAt
		}
		row.UpdatedAt = row.UpdatedAt.UTC()
		v.Items = append(v.Items, row)
	}
	if err = rows.Err(); err != nil {
		return v, err
	}
	if len(v.Items) == 0 || invalidDay {
		v.Unavailable = "缺少完整的同一业务日资金账面"
		for i := range v.Items {
			v.Items[i].Missing = v.Unavailable
		}
		return v, nil
	}
	v.Cutoff = cutoff.In(time.FixedZone("Beijing", 8*3600)).Format(time.RFC3339Nano)
	digits, rounding, err := currencyRule(ctx, tx, "CNY")
	if errors.Is(err, errCurrencyRule) {
		for i := range v.Items {
			v.Items[i].Missing = "缺少人民币结算精度或取整规则"
		}
		return v, nil
	}
	if err != nil {
		return v, err
	}
	err = v.translate(digits, rounding)
	return v, err
}

func (s *reconciliation) book(c *gin.Context) {
	ctx := c.Request.Context()
	var v reconcileView
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var err error
		v, err = reconcileBook(ctx, tx, actor(c), c.Query("account"), false)
		return err
	})
	if err != nil {
		reconcileFail(c, err)
		return
	}
	c.JSON(200, v)
}
