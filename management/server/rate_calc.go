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
}

func (in rateTrial) validate() error {
	if !idPattern.MatchString(in.Account) || !opsCode.MatchString(in.Contract) || !opsDate(in.Day) || !opsDecimal.MatchString(in.Price) || rateNumber(in.Price).Sign() <= 0 || in.Lots < 1 || in.Lots > 999999999 {
		return rateBad("请检查账户、合约、日期、正价格与手数")
	}
	if !slices.Contains([]string{"long", "short"}, in.Side) || !slices.Contains([]string{"spec", "hedge"}, in.Hedge) || !slices.Contains([]string{"day", "night"}, in.Holding) || !slices.Contains([]string{"normal", "delivery", "holiday"}, in.Event) || !slices.Contains(rateActions, in.Action) {
		return rateBad("请核对方向、投保、持仓、收费动作与情景")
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
	Percent string `json:"percent"`
	Fixed   string `json:"fixed"`
	Amount  string `json:"amount"`
	Tier    int    `json:"tier"`
}
type rateQuote struct {
	Amount   string      `json:"amount,omitempty"`
	Missing  string      `json:"missing,omitempty"`
	Floor    *rateSource `json:"floor,omitempty"`
	Company  *rateSource `json:"company,omitempty"`
	Side     string      `json:"side,omitempty"`
	Notional string      `json:"notional,omitempty"`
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
	var out rateResult
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var group string
		err := tx.QueryRow(ctx, "SELECT group_name FROM manager_accounts WHERE id=$1", in.Account).Scan(&group)
		if errors.Is(err, pgx.ErrNoRows) || err == nil && !p.includesAccount(in.Account, group) {
			return rateIssue{404, "账户不可用"}
		}
		if err != nil {
			return err
		}
		out, err = resolveRates(ctx, tx, in)
		return err
	})
	if err != nil {
		rateFailure(c, err)
		return
	}
	c.JSON(200, out)
}

// resolveRates needs a caller-authorized account and an existing consistent
// snapshot. It performs no writes or network calls. Missing amounts are explicit.
func resolveRates(ctx context.Context, tx pgx.Tx, in rateTrial) (rateResult, error) {
	var out rateResult
	if err := in.validate(); err != nil {
		return out, err
	}
	ref, err := rateReference(ctx, tx, in.Contract)
	if err != nil {
		return out, err
	}
	out.rateContract = ref
	out.Digits, out.Rounding, err = currencyRule(ctx, tx, ref.Currency)
	if errors.Is(err, errCurrencyRule) {
		out.Margin.Missing = err.Error()
		out.Fee.Missing = err.Error()
		return out, nil
	}
	if err != nil {
		return out, err
	}
	// For each selector resolve its latest approved revision BEFORE testing end
	// dates. An expired replacement cannot resurrect a superseded version.
	rows, err := tx.Query(ctx, `SELECT DISTINCT ON(r.selector) b.id::text,r.rule
 FROM manager_rate_rules r JOIN manager_rate_batches b ON r.batch_id=b.id
 JOIN manager_accounts a ON a.id=$1
 WHERE b.state='approved' AND r.currency=$2 AND r.starts<=$3::text::date AND (
 r.scope='system' OR (r.scope='exchange' AND r.target=$4)
 OR (r.scope='product' AND r.target=$5) OR (r.scope='contract' AND r.target=$6)
 OR (r.scope='group' AND r.target=a.group_name) OR (r.scope='account' AND r.target=a.id))
 ORDER BY r.selector, r.version DESC`, in.Account, ref.Currency, in.Day, ref.Market, ref.Product, in.Contract)
	if err != nil {
		return out, err
	}
	rules, err := pgx.CollectRows(rows, pgx.RowToStructByPos[rateCandidate])
	if err != nil {
		return out, err
	}
	primary := rateNotional(in.Price, in.Lots, ref.Multiplier)
	out.Fee, _, err = quoteRate(rules, in, "fee", primary, out.Digits, out.Rounding)
	if err != nil {
		return out, err
	}
	if in.Mode == "spread" {
		pair, err := rateReference(ctx, tx, in.Pair)
		if err != nil {
			return out, err
		}
		if pair.Market != ref.Market || pair.Currency != ref.Currency {
			return out, rateBad("组合需要同市场、同币种合约")
		}
		primary.Add(primary, rateNotional(in.PairPrice, in.PairLots, pair.Multiplier))
	}
	var m *big.Rat
	out.Margin, m, err = quoteRate(rules, in, "margin", primary, out.Digits, out.Rounding)
	if err != nil || in.Mode != "larger" {
		return out, err
	}
	other := in
	other.Lots = in.PairLots
	other.Price = in.PairPrice
	if in.Side == "long" {
		other.Side = "short"
	} else {
		other.Side = "long"
	}
	quote, second, err := quoteRate(rules, other, "margin", rateNotional(other.Price, other.Lots, ref.Multiplier), out.Digits, out.Rounding)
	if err != nil {
		return out, err
	}
	if second == nil || m == nil {
		out.Margin = rateQuote{Missing: "单向大边需要多空两侧的交易所底线"}
		return out, nil
	}
	if second.Cmp(m) > 0 {
		quote, out.Margin = out.Margin, quote
	}
	out.Opposite = &quote
	return out, nil
}

func rateNotional(price string, lots int, multiplier int64) *big.Rat {
	return new(big.Rat).Mul(rateNumber(price), big.NewRat(int64(lots)*multiplier, 1))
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

func rateAmount(c rateCandidate, value *big.Rat, lots int, digits int, rounding string) (*rateSource, *big.Rat, error) {
	r := c.Rule
	if err := r.validate(); err != nil {
		return nil, nil, err
	}
	src := &rateSource{rateCandidate: c, Percent: r.Percent, Fixed: r.Fixed}
	for _, tier := range r.Tiers {
		if lots < tier.Lots {
			break
		}
		src.Percent, src.Fixed, src.Tier = tier.Percent, tier.Fixed, tier.Lots
	}
	ratio := new(big.Rat).Quo(rateNumber(src.Percent), big.NewRat(100, 1))
	amount := new(big.Rat).Mul(value, ratio)
	amount.Add(amount, new(big.Rat).Mul(rateNumber(src.Fixed), big.NewRat(int64(lots), 1)))
	if minimum := rateNumber(r.Minimum); amount.Cmp(minimum) < 0 {
		amount = minimum
	}
	for _, discount := range []string{r.Discount, r.Rebate} {
		factor := new(big.Rat).Sub(big.NewRat(100, 1), rateNumber(discount))
		amount.Mul(amount, factor).Quo(amount, big.NewRat(100, 1))
	}
	var err error
	src.Amount, err = moneyText(amount, digits, rounding)
	return src, amount, err
}

func quoteRate(rules []rateCandidate, in rateTrial, kind string, value *big.Rat, digits int, rounding string) (rateQuote, *big.Rat, error) {
	quote := rateQuote{Side: in.Side, Notional: strings.TrimRight(strings.TrimRight(value.FloatString(8), "0"), ".")}
	floor := ratePick(rules, in, kind, true)
	if floor == nil {
		quote.Missing = "缺少此币种、模式及条件下已复核的交易所底线"
		return quote, nil, nil
	}
	var amount *big.Rat
	var err error
	quote.Floor, amount, err = rateAmount(*floor, value, in.Lots, digits, rounding)
	if err != nil {
		return quote, nil, err
	}
	if company := ratePick(rules, in, kind, false); company != nil {
		var add *big.Rat
		quote.Company, add, err = rateAmount(*company, value, in.Lots, digits, rounding)
		if err != nil {
			return quote, nil, err
		}
		if kind == "fee" {
			amount.Add(amount, add)
		} else if add.Cmp(amount) > 0 {
			amount = add
		}
	}
	quote.Amount, err = moneyText(amount, digits, rounding)
	return quote, amount, err
}
