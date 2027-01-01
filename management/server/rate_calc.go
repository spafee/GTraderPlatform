package main

import (
	"context"
	"errors"
	"math/big"
	"slices"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type rateTrial struct {
	Account   string `json:"account"`
	Contract  string `json:"contract"`
	Day       string `json:"day"`
	Price     string `json:"price"`
	Lots      int    `json:"lots"`
	Side      string `json:"side"`
	Hedge     string `json:"hedge"`
	Holding   string `json:"holding"`
	Event     string `json:"event"`
	Action    string `json:"action"`
	Mode      string `json:"mode"`
	Pair      string `json:"pair"`
	PairPrice string `json:"pairPrice"`
	PairLots  int    `json:"pairLots"`
	// Nil means unknown. An explicit zero is the start of a proven interval.
	PriorDayLots   *int `json:"priorDayLots,omitempty"`
	PriorMonthLots *int `json:"priorMonthLots,omitempty"`
}

func (in rateTrial) validate() error {
	if !idPattern.MatchString(in.Account) || !opsCode.MatchString(in.Contract) || !opsDate(in.Day) || !opsDecimal.MatchString(in.Price) || rateNumber(in.Price).Sign() <= 0 || in.Lots < 1 || in.Lots > 999999999 {
		return rateBad("请检查账户、合约、日期、正价格与手数")
	}
	if !slices.Contains([]string{"long", "short"}, in.Side) || !slices.Contains([]string{"spec", "hedge", "arbitrage"}, in.Hedge) || !slices.Contains([]string{"day", "night"}, in.Holding) || !slices.Contains([]string{"normal", "delivery", "holiday"}, in.Event) || !slices.Contains(rateActions, in.Action) {
		return rateBad("请核对方向、交易用途、持仓、收费动作与情景")
	}
	for _, prior := range []*int{in.PriorDayLots, in.PriorMonthLots} {
		if prior != nil && (*prior < 0 || int64(*prior) > maxRateVolume-int64(in.Lots)) {
			return rateBad("本笔前累计手数超出有效范围")
		}
	}
	if in.PriorDayLots != nil && in.PriorMonthLots != nil && *in.PriorMonthLots < *in.PriorDayLots {
		return rateBad("本月累计手数不能小于当日累计手数")
	}
	if in.Mode == "single" {
		if in.Pair != "" || in.PairPrice != "" || in.PairLots != 0 {
			return rateBad("单腿不应指定对手仓位")
		}
		return nil
	}
	if !opsDecimal.MatchString(in.PairPrice) || rateNumber(in.PairPrice).Sign() <= 0 || in.PairLots < 1 || in.PairLots > 999999999 {
		return rateBad("请指定另一方向的正价格和手数")
	}
	if in.Mode == "larger" && in.Pair == in.Contract {
		return nil
	}
	if in.Mode == "spread" && opsCode.MatchString(in.Pair) && in.Pair != in.Contract && in.PairLots == in.Lots {
		return nil
	}
	return rateBad("大边使用同一合约，组合须为两个不同合约的一比一反向头寸")
}

type rateCandidate struct {
	Batch string   `json:"batch"`
	Rule  rateRule `json:"rule"`
}
type rateSource struct {
	rateCandidate
	Percent  string `json:"percent"`
	Fixed    string `json:"fixed"`
	Amount   string `json:"amount"`
	Tier     int    `json:"tier"`
	TierLots int    `json:"tierLots"`
}
type rateQuote struct {
	ExchangeCost   string      `json:"exchangeCost,omitempty"`
	CompanyIncome  string      `json:"companyIncome,omitempty"`
	DiscountAmount string      `json:"discountAmount,omitempty"`
	RebateAmount   string      `json:"rebateAmount,omitempty"`
	Amount         string      `json:"amount,omitempty"`
	Missing        string      `json:"missing,omitempty"`
	Floor          *rateSource `json:"floor,omitempty"`
	Company        *rateSource `json:"company,omitempty"`
	Side           string      `json:"side,omitempty"`
	Notional       string      `json:"notional,omitempty"`
}
type rateResult struct {
	rateContract
	Rounding string     `json:"rounding"`
	Digits   int        `json:"digits"`
	Margin   rateQuote  `json:"margin"`
	Fee      rateQuote  `json:"fee"`
	Opposite *rateQuote `json:"opposite,omitempty"`
}

func (s rateService) trial(c *gin.Context) {
	var in rateTrial
	if !readBody(c, &in) {
		return
	}
	if err := in.validate(); err != nil {
		rateFailure(c, err)
		return
	}
	p, ctx := actor(c), c.Request.Context()
	id, ok := approvalFocus(c)
	if !ok {
		return
	}
	var out rateResult
	var comparison rateImpact
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var group string
		err := tx.QueryRow(ctx, "SELECT group_name FROM manager_accounts WHERE id=$1", in.Account).Scan(&group)
		if errors.Is(err, pgx.ErrNoRows) || err == nil && !p.includesAccount(in.Account, group) {
			return rateIssue{404, "账户不可用"}
		}
		if err != nil {
			return err
		}
		if id != 0 {
			comparison, err = previewRateChange(ctx, tx, p, in, id)
			return err
		}
		out, err = resolveRates(ctx, tx, in)
		return err
	})
	if err != nil {
		rateFailure(c, err)
		return
	}
	if id != 0 {
		c.JSON(200, comparison)
		return
	}
	c.JSON(200, out)
}

// resolveRates materializes a single approved snapshot. Historical trials
// and the trading adapter can reuse the same pure pricing functions.
func resolveRates(ctx context.Context, tx pgx.Tx, in rateTrial) (rateResult, error) {
	if err := in.validate(); err != nil {
		return rateResult{}, err
	}
	return quoteRateVersion(ctx, tx, in, 0)
}

// Only an authorized trial may pass a nonzero pending batch.
func quoteRateVersion(ctx context.Context, tx pgx.Tx, in rateTrial, batch int64) (rateResult, error) {
	snapshot, err := selectRateSnapshot(ctx, tx, in.Account, in.Contract, in.Day, nil, batch)
	if errors.Is(err, errCurrencyRule) {
		out := rateResult{rateContract: snapshot.rateContract}
		out.Margin.Missing, out.Fee.Missing = err.Error(), err.Error()
		return out, nil
	}
	if err != nil {
		return rateResult{}, err
	}
	if in.Mode == "spread" {
		pair, err := rateReference(ctx, tx, in.Pair)
		if err != nil {
			return rateResult{}, err
		}
		return snapshot.quoteWithPair(in, &pair)
	}
	return snapshot.quote(in)
}

func rateNotional(price string, lots int, multiplier int64) *big.Rat {
	units := new(big.Int).Mul(big.NewInt(int64(lots)), big.NewInt(multiplier))
	return new(big.Rat).Mul(rateNumber(price), new(big.Rat).SetInt(units))
}

// Among applicable non-exchange layers, narrower ownership wins. At one
// layer prefer the exact instrument, scenario, operation, direction, hedge
// flag and holding period (in that order), then the later start date.
func rateRank(r rateRule, in rateTrial, kind string) int {
	if r.Kind != kind || r.Start > in.Day || r.End != "" && r.End < in.Day || r.Instrument != "" && r.Instrument != in.Contract {
		return -1
	}
	if kind == "margin" && (r.Mode != in.Mode || r.Mode == "spread" && r.Pair != in.Pair) {
		return -1
	}
	score := slices.Index(rateLevels, r.Scope) * 256
	if r.Instrument != "" {
		score += 128
	}
	for i, vals := range [][2]string{{r.Event, in.Event}, {r.Side, in.Side}, {r.Hedge, in.Hedge}, {r.Holding, in.Holding}} {
		if vals[0] == "any" {
			continue
		}
		if vals[0] != vals[1] {
			return -1
		}
		score += []int{64, 4, 2, 1}[i]
	}
	if r.Action == in.Action {
		score += 32
	} else if r.Action == "close" && strings.HasPrefix(in.Action, "close") {
		score += 16
	} else if r.Action != "any" {
		return -1
	}
	return score
}

func ratePick(rules []rateCandidate, in rateTrial, kind string, floor bool) *rateCandidate {
	var match *rateCandidate
	best := -1
	for i, c := range rules {
		if (c.Rule.Scope == "exchange") != floor {
			continue
		}
		rank := rateRank(c.Rule, in, kind)
		if rank < 0 {
			continue
		}
		if rank > best || rank == best && match != nil && c.Rule.Start > match.Rule.Start {
			match = &rules[i]
			best = rank
		}
	}
	return match
}
