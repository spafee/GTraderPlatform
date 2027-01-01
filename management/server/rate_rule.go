package main

import (
	"context"
	"encoding/json"
	"errors"
	"math/big"
	"slices"
	"strings"

	"github.com/jackc/pgx/v5"
)

type rateTier struct {
	Lots    int    `json:"lots"`
	Percent string `json:"percent"`
	Fixed   string `json:"fixed"`
}

// A new start date schedules a separate window. Changing an amount or the
// inclusive end date creates a new revision of the same selector.
type rateSelector struct {
	Kind       string `json:"kind"`
	Scope      string `json:"scope"`
	Target     string `json:"target"`
	Currency   string `json:"currency"`
	Start      string `json:"start"`
	Side       string `json:"side"`
	Hedge      string `json:"hedge"`
	Holding    string `json:"holding"`
	Event      string `json:"event"`
	Action     string `json:"action"`
	Mode       string `json:"mode"`
	Instrument string `json:"instrument"`
	Pair       string `json:"pair"`
}
type rateRule struct {
	rateSelector
	// Pricing and tier selection are versioned economic terms, not selectors.
	// An old rule defaults to an absolute margin or an additive company fee.
	Pricing   string     `json:"pricing,omitempty"`
	Factor    string     `json:"factor,omitempty"`
	TierBasis string     `json:"tierBasis,omitempty"`
	End       string     `json:"end"`
	Percent   string     `json:"percent"`
	Fixed     string     `json:"fixed"`
	Minimum   string     `json:"minimum"`
	Discount  string     `json:"discount"`
	Rebate    string     `json:"rebate"`
	Tiers     []rateTier `json:"tiers"`
	Version   int        `json:"version"`
}

var rateLevels = []string{"system", "exchange", "product", "contract", "counter", "group", "master", "account"}
var rateActions = []string{"open", "close", "closeToday", "closeYesterday", "order", "cancel", "other"}

type rateIssue struct {
	status  int
	message string
}

func (i rateIssue) Error() string { return i.message }

func rateBad(message string) error { return rateIssue{400, message} }

func rateNumber(text string) *big.Rat {
	v, _ := new(big.Rat).SetString(text)
	return v
}

func ratePct(text string) bool {
	return opsDecimal.MatchString(text) && rateNumber(text).Cmp(big.NewRat(100, 1)) <= 0
}

func (r rateRule) pricing() string {
	if r.Pricing != "" {
		return r.Pricing
	}
	if r.Kind == "fee" && r.Scope != "exchange" {
		return "add"
	}
	return "absolute"
}

func (r rateRule) validate() error {
	if !slices.Contains(rateLevels, r.Scope) || r.Scope == "system" && r.Target != "" || r.Scope != "system" && !validText(r.Target, 40) || strings.TrimSpace(r.Target) != r.Target || !opsCurrency.MatchString(r.Currency) {
		return rateBad("请检查规则层级、对象与计价币种")
	}
	if !opsDate(r.Start) || r.End != "" && (!opsDate(r.End) || r.End < r.Start) || r.Version < 0 || r.Version > 2147483646 {
		return rateBad("请核对版本和起止日期")
	}
	if !slices.Contains([]string{"any", "long", "short"}, r.Side) || !slices.Contains([]string{"any", "spec", "hedge", "arbitrage"}, r.Hedge) || !slices.Contains([]string{"any", "day", "night"}, r.Holding) || !slices.Contains([]string{"any", "normal", "delivery", "holiday"}, r.Event) {
		return rateBad("请核对方向、交易用途、持仓及调整情景")
	}
	if !ratePct(r.Percent) || !opsDecimal.MatchString(r.Fixed) || !opsDecimal.MatchString(r.Minimum) || !ratePct(r.Discount) || !ratePct(r.Rebate) {
		return rateBad("请按十进制填写金额与比例，最多 8 位小数，比例为 0 至 100")
	}
	if r.Instrument != "" && !opsCode.MatchString(r.Instrument) {
		return rateBad("限定合约代码无效")
	}
	if r.Scope == "contract" && r.Instrument != "" && r.Instrument != r.Target {
		return rateBad("合约层级与限定合约不一致")
	}
	if r.Mode == "spread" {
		if r.Instrument == "" || !opsCode.MatchString(r.Pair) || r.Instrument == r.Pair {
			return rateBad("组合保证金须指定两个不同的合约")
		}
	} else if r.Pair != "" {
		return rateBad("仅组合保证金可指定配对合约")
	}
	noAdjust := rateNumber(r.Discount).Sign() == 0 && rateNumber(r.Rebate).Sign() == 0
	basis := r.pricing()
	if !slices.Contains([]string{"follow", "add", "multiple", "absolute"}, basis) || r.Scope == "exchange" && basis != "absolute" {
		return rateBad("交易所底线须为绝对标准，请检查计价方式")
	}
	if basis == "multiple" {
		if !opsDecimal.MatchString(r.Factor) || rateNumber(r.Factor).Cmp(big.NewRat(1, 1)) < 0 {
			return rateBad("交易所倍数必须大于等于 1，最多 8 位小数")
		}
	} else if r.Factor != "" {
		return rateBad("仅按交易所倍数计价时可填写倍数")
	}
	noPrice := rateNumber(r.Percent).Sign() == 0 && rateNumber(r.Fixed).Sign() == 0
	if (basis == "follow" || basis == "multiple") && (!noPrice || rateNumber(r.Minimum).Sign() != 0 || len(r.Tiers) > 0 || basis == "follow" && !noAdjust) {
		return rateBad("跟随和倍数模式不使用独立标准、最低费或阶梯，跟随模式不可调整费用")
	}
	if r.TierBasis != "" && r.TierBasis != "fill" && ((r.TierBasis != "day" && r.TierBasis != "month") || len(r.Tiers) == 0 || r.Kind != "fee") {
		return rateBad("日累计或月累计仅适用于包含阶梯的手续费")
	}
	switch r.Kind {
	case "margin":
		if r.Action != "any" || !slices.Contains([]string{"single", "larger", "spread"}, r.Mode) || !noAdjust || rateNumber(r.Minimum).Sign() != 0 || len(r.Tiers) > 0 {
			return rateBad("保证金不适用收费动作、减免、返还、最低费或阶梯")
		}
		if (basis == "absolute" || basis == "add") && noPrice {
			return rateBad("保证金的比例和固定金额不可同时为零")
		}
	case "fee":
		if r.Mode != "single" || r.Action != "any" && !slices.Contains(rateActions, r.Action) || r.Scope == "exchange" && !noAdjust || len(r.Tiers) > 12 {
			return rateBad("请核对收费动作和阶梯。交易所底线不参与减免或返还")
		}
		last := 1
		for _, tier := range r.Tiers {
			if tier.Lots <= last || tier.Lots > 999999999 || !ratePct(tier.Percent) || !opsDecimal.MatchString(tier.Fixed) {
				return rateBad("阶梯起始手数从 2 起严格递增，并填写比例及每手金额")
			}
			last = tier.Lots
		}
	default:
		return rateBad("请指定保证金或手续费")
	}
	return nil
}

type rateContract struct {
	Market     string `json:"market"`
	Product    string `json:"product"`
	Currency   string `json:"currency"`
	Multiplier int64  `json:"multiplier"`
}

func rateReference(ctx context.Context, tx pgx.Tx, code string) (rateContract, error) {
	var out rateContract
	err := tx.QueryRow(ctx, `SELECT p.market,p.code,p.currency,c.multiplier
 FROM manager_ops_contract c JOIN manager_ops_product p ON p.code=c.product WHERE c.code=$1`, code).Scan(&out.Market, &out.Product, &out.Currency, &out.Multiplier)
	if errors.Is(err, pgx.ErrNoRows) {
		return out, rateBad("合约未维护")
	}
	return out, err
}

func (r rateRule) checkWrite(ctx context.Context, tx pgx.Tx, p principal) error {
	if err := r.validate(); err != nil {
		return err
	}
	var exists bool
	var err error
	if r.Scope == "account" {
		var group, status string
		err = tx.QueryRow(ctx, "SELECT group_name,status FROM manager_accounts WHERE id=$1 FOR SHARE", r.Target).Scan(&group, &status)
		if errors.Is(err, pgx.ErrNoRows) || err == nil && !p.includesAccount(r.Target, group) {
			return rateIssue{404, "未找到可管理账户"}
		}
		if status == "已销户" {
			return rateIssue{409, "账户已销户，不能再变更费率"}
		}
		exists = true
	} else if r.Scope == "group" {
		if !p.managesGroup(r.Target) {
			return rateIssue{403, "无权维护该账户组"}
		}
		err = tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_account_groups WHERE name=$1)", r.Target).Scan(&exists)
	} else {
		if !p.AllAccounts {
			return rateIssue{403, "全局费率需要全部账户范围"}
		}
		switch r.Scope {
		case "system":
			exists = true
		case "master":
			err = tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_accounts WHERE id=$1 AND level='主账户' AND status<>'已销户')", r.Target).Scan(&exists)
		case "counter":
			err = tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_counter_accounts WHERE code=$1 AND enabled)", r.Target).Scan(&exists)
		case "exchange":
			err = tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_ops_exchange WHERE code=$1)", r.Target).Scan(&exists)
		case "product":
			err = tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_ops_product WHERE code=$1 AND currency=$2)", r.Target, r.Currency).Scan(&exists)
		case "contract":
			err = tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_ops_contract c JOIN manager_ops_product p ON c.product=p.code WHERE c.code=$1 AND p.currency=$2)", r.Target, r.Currency).Scan(&exists)
		}
	}
	if err != nil {
		return err
	}
	if !exists {
		return rateBad("作用对象不存在或币种不匹配")
	}
	if _, _, err := currencyRule(ctx, tx, r.Currency); err != nil {
		if errors.Is(err, errCurrencyRule) {
			return rateBad(err.Error())
		}
		return err
	}
	if r.Instrument != "" {
		ref, err := rateReference(ctx, tx, r.Instrument)
		if err != nil {
			return err
		}
		if ref.Currency != r.Currency || r.Scope == "exchange" && ref.Market != r.Target || r.Scope == "product" && ref.Product != r.Target {
			return rateBad("限定合约不属于指定市场、品种或币种")
		}
		if r.Mode == "spread" {
			second, err := rateReference(ctx, tx, r.Pair)
			if err != nil {
				return err
			}
			if ref.Currency != second.Currency || ref.Market != second.Market {
				return rateBad("组合保证金的两个合约须同市场和同币种")
			}
		}
	}
	return nil
}

// The version identity excludes amounts and application state.
func rateIdentity(r rateRule) string {
	raw, _ := json.Marshal(r.rateSelector)
	return string(raw)
}
