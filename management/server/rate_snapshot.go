package main

import (
	"context"
	"math/big"

	"github.com/jackc/pgx/v5"
)

// A tariff correction may change prices but cannot move yesterday's fills
// to the current group, master or counter.
type rateOwnership struct {
	Group   string `json:"group"`
	Master  string `json:"master"`
	Counter string `json:"counter"`
}

// rateSnapshot contains the economic inputs, including the exact approved
// revisions. It is built inside the caller's account-authorized transaction
// and is independent of subsequent account, group or tariff changes.
type rateSnapshot struct {
	Account  string `json:"account"`
	Contract string `json:"contract"`
	Day      string `json:"day"`
	rateContract
	Digits    int             `json:"digits"`
	Rounding  string          `json:"rounding"`
	Ownership *rateOwnership  `json:"ownership,omitempty"`
	Rules     []rateCandidate `json:"rules"`
}

func loadRateSnapshot(ctx context.Context, tx pgx.Tx, account, contract, day string) (rateSnapshot, error) {
	return selectRateSnapshot(ctx, tx, account, contract, day, nil, 0)
}

func repriceSnapshot(ctx context.Context, tx pgx.Tx, original rateSnapshot, day string) (rateSnapshot, error) {
	if original.Ownership == nil || original.Ownership.Group == "" || original.Day != day {
		return rateSnapshot{}, rateBad("原交易日缺少可核对的费率归属，禁止按当前关系重算")
	}
	return selectRateSnapshot(ctx, tx, original.Account, original.Contract, day, original.Ownership, 0)
}

func selectRateSnapshot(ctx context.Context, tx pgx.Tx, account, contract, day string, ownership *rateOwnership, preview int64) (rateSnapshot, error) {
	s := rateSnapshot{Account: account, Contract: contract, Day: day}
	if !idPattern.MatchString(account) || !opsCode.MatchString(contract) || !opsDate(day) {
		return s, rateBad("费率快照账户、合约或交易日无效")
	}
	var err error
	s.rateContract, err = rateReference(ctx, tx, contract)
	if err != nil {
		return s, err
	}
	s.Digits, s.Rounding, err = currencyRule(ctx, tx, s.Currency)
	if err != nil {
		return s, err
	}
	var owner rateOwnership
	if ownership != nil {
		owner = *ownership
	} else {
		err = tx.QueryRow(ctx, `SELECT a.group_name,coalesce(a.parent_id,CASE WHEN a.level='主账户' THEN a.id ELSE '' END),coalesce(r.counter,'')
   FROM manager_accounts a LEFT JOIN manager_account_routes r ON r.master=coalesce(a.parent_id,a.id) AND r.market=$2
   WHERE a.id=$1`, account, s.Market).Scan(&owner.Group, &owner.Master, &owner.Counter)
		if err != nil {
			return s, err
		}
	}
	s.Ownership = &owner
	// Choose the latest approved revision before testing end dates. A
	// superseded rule cannot reappear when its replacement expires.
	rows, err := tx.Query(ctx, `SELECT batch,rule FROM (
	SELECT DISTINCT ON(r.selector) b.id::text AS batch,r.rule,r.selector
	FROM manager_rate_rules r JOIN manager_rate_batches b ON r.batch_id=b.id
	WHERE (b.state='approved' OR (b.state='pending' AND b.id=$10 AND $10::bigint>0)) AND r.currency=$2 AND r.starts<=$3::text::date
	  AND coalesce(r.rule->>'instrument','') IN ('',$6)
	  AND (r.scope='system' OR (r.scope='exchange' AND r.target=$4)
	    OR (r.scope='product' AND r.target=$5) OR (r.scope='contract' AND r.target=$6)
	    OR (r.scope='group' AND r.target=$7) OR (r.scope='account' AND r.target=$1)
     OR (r.scope='master' AND r.target=nullif($8,'')) OR (r.scope='counter' AND r.target=nullif($9,'')))
	ORDER BY r.selector,r.version DESC) latest
	WHERE coalesce(rule->>'end','')='' OR rule->>'end'>=$3::text
	ORDER BY selector`, account, s.Currency, day, s.Market, s.Product, contract, owner.Group, owner.Master, owner.Counter, preview)
	if err != nil {
		return s, err
	}
	s.Rules, err = pgx.CollectRows(rows, pgx.RowToStructByPos[rateCandidate])
	return s, err
}

func (s rateSnapshot) check(in rateTrial) error {
	if in.Account != s.Account || in.Contract != s.Contract || in.Day != s.Day || s.Multiplier <= 0 || s.Rounding == "" {
		return rateBad("费率快照与账户、交易日或合约不一致")
	}
	return in.validate()
}

// marginPerLot keeps full precision. Round only after multiplying by the
// actual position volume. Fees and fee tier counters are irrelevant here.
func (s rateSnapshot) marginPerLot(in rateTrial) (*big.Rat, error) {
	if in.Mode == "" {
		in.Mode = "single"
	}
	if in.Mode != "single" {
		return nil, rateBad("每手保证金仅用于单腿")
	}
	if in.Action == "" {
		in.Action = "open"
	}
	in.Lots = 1
	in.PriorDayLots, in.PriorMonthLots = nil, nil
	if err := s.check(in); err != nil {
		return nil, err
	}
	q, m, err := quoteRate(s.Rules, in, "margin", rateNotional(in.Price, 1, s.Multiplier), s.Digits, s.Rounding)
	if err != nil {
		return nil, err
	}
	if m == nil {
		return nil, rateBad(q.Missing)
	}
	return m, nil
}

func (s rateSnapshot) quote(in rateTrial) (rateResult, error) {
	return s.quoteWithPair(in, nil)
}

func (s rateSnapshot) quoteWithPair(in rateTrial, pair *rateContract) (rateResult, error) {
	out := rateResult{rateContract: s.rateContract, Digits: s.Digits, Rounding: s.Rounding}
	if err := s.check(in); err != nil {
		return out, err
	}
	primary := rateNotional(in.Price, in.Lots, s.Multiplier)
	var err error
	out.Fee, _, err = quoteRate(s.Rules, in, "fee", primary, s.Digits, s.Rounding)
	if err != nil {
		return out, err
	}
	if in.Mode == "spread" {
		if pair == nil || pair.Market != s.Market || pair.Currency != s.Currency || pair.Multiplier <= 0 {
			return out, rateBad("组合需要同市场、同币种合约")
		}
		primary.Add(primary, rateNotional(in.PairPrice, in.PairLots, pair.Multiplier))
	}
	var m *big.Rat
	out.Margin, m, err = quoteRate(s.Rules, in, "margin", primary, s.Digits, s.Rounding)
	if err != nil || in.Mode != "larger" {
		return out, err
	}
	other := in
	other.Lots, other.Price = in.PairLots, in.PairPrice
	if in.Side == "long" {
		other.Side = "short"
	} else {
		other.Side = "long"
	}
	q, second, err := quoteRate(s.Rules, other, "margin", rateNotional(other.Price, other.Lots, s.Multiplier), s.Digits, s.Rounding)
	if err != nil {
		return out, err
	}
	if second == nil || m == nil {
		out.Margin = rateQuote{Missing: "单向大边需要多空两侧的交易所底线"}
		return out, nil
	}
	if second.Cmp(m) > 0 {
		q, out.Margin = out.Margin, q
	}
	out.Opposite = &q
	return out, nil
}
