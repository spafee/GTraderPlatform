package main

import (
	"context"
	"errors"
	"math/big"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/marketwire"
)

type dailyBinding struct {
	Account   string `json:"account"`
	Contract  string `json:"contract"`
	FillPrice string `json:"fillPrice"`
}
type dailyRateView struct {
	dailyBinding
	Version           string `json:"version"`
	Currency          string `json:"currency"`
	Day               string `json:"day"`
	Mark              string `json:"mark"`
	PriceRevision     string `json:"priceRevision"`
	Opening           string `json:"opening"`
	RiskMargin        string `json:"riskMargin"`
	SettlementMargin  string `json:"settlementMargin"`
	OpenFee           string `json:"openFee"`
	CloseTodayFee     string `json:"closeTodayFee"`
	CloseYesterdayFee string `json:"closeYesterdayFee"`
	MarginSource      string `json:"marginSource"`
	FeeSource         string `json:"feeSource"`
}
type dailyRates struct {
	Current dailyRateView `json:"current"`
	Next    dailyRateView `json:"next"`
}
type dailyCard struct {
	SettlementBasis bool `json:",omitempty"`
	Snapshot        rateSnapshot
	Terms           marketwire.Terms
	View            dailyRateView
}
type dailyPair struct{ Current, Next dailyCard }

func (p dailyPair) view() dailyRates { return dailyRates{p.Current.View, p.Next.View} }
func dailyError(msg string) error    { return rollIssue{409, msg} }
func pricingError(err error) error {
	var q rateIssue
	switch {
	case errors.As(err, &q):
		return rollIssue{q.status, q.message}
	case errors.Is(err, errCurrencyRule):
		return dailyError("缺少币种精度或取整规则")
	default:
		return err
	}
}
func scaleMinor(n int) *big.Rat {
	return new(big.Rat).SetInt(new(big.Int).Exp(big.NewInt(10), big.NewInt(int64(n)), nil))
}
func minorValue(raw string, digits int) (int64, error) {
	n, ok := new(big.Rat).SetString(raw)
	if !ok {
		return 0, dailyError("缺少费用或资金计价依据")
	}
	n.Mul(n, scaleMinor(digits))
	if !n.IsInt() || !n.Num().IsInt64() {
		return 0, dailyError("金额精度或范围超出交易端限制")
	}
	return n.Num().Int64(), nil
}
func minorDisplay(n int64, digits int) string {
	return new(big.Rat).Quo(big.NewRat(n, 1), scaleMinor(digits)).FloatString(digits)
}
func priceTicks(raw string, t marketwire.Terms) (int64, error) {
	if !opsDecimal.MatchString(raw) || t.TickCoefficient <= 0 {
		return 0, dailyError("价格或最小变动单位无效")
	}
	n := new(big.Rat).Mul(rateNumber(raw), scaleMinor(t.TickScale))
	n.Quo(n, big.NewRat(t.TickCoefficient, 1))
	if !n.IsInt() || !n.Num().IsInt64() || n.Sign() <= 0 {
		return 0, dailyError("行情或结算价必须是正数且符合最小变动单位")
	}
	return n.Num().Int64(), nil
}
func (t dailyCard) input(action, price string) rateTrial {
	in := trialRateInput(t.Snapshot.Account, t.Snapshot.Contract, t.Snapshot.Day, price, "多", 1)
	in.Action = action
	if action == "closeYesterday" {
		in.Holding = "night"
	}
	return in
}
func (c dailyCard) overnight(price string) rateTrial {
	in := c.input("open", price)
	in.Holding = "night"
	return in
}
func (c *dailyCard) mark(price, revision string) error {
	t := &c.Terms
	ticks, err := priceTicks(price, *t)
	if err != nil {
		return err
	}
	cost, err := c.Snapshot.marginPerLot(c.overnight(price))
	if err != nil {
		return err
	}
	c.View.SettlementMargin, err = moneyText(cost, t.Digits, t.Rounding)
	if err != nil {
		return err
	}
	// Preserve the unrounded per-lot margin so C++ rounds the entire position once.
	cost.Mul(cost, scaleMinor(t.Digits))
	if cost.Sign() <= 0 || !cost.Num().IsInt64() || !cost.Denom().IsInt64() {
		return dailyError("整仓保证金比例超出可表示范围")
	}
	t.MarkTicks, t.Numerator, t.Denominator = ticks, cost.Num().Int64(), cost.Denom().Int64()
	c.View.Mark, c.View.PriceRevision = price, revision
	return nil
}
func newDailyCard(s rateSnapshot, price string, tick int64, scale int, opening int64) (dailyCard, error) {
	t := marketwire.Terms{Account: s.Account, Contract: s.Contract, Currency: s.Currency, Digits: s.Digits, TickCoefficient: tick, TickScale: scale, Multiplier: s.Multiplier, Opening: opening, Day: s.Day, Rounding: s.Rounding, Denominator: 1, CloseToday: "-", CloseYesterday: "-"}
	var c dailyCard
	fill, err := priceTicks(price, t)
	if err != nil || fill < 2 {
		return c, dailyError("模拟成交价至少为两个最小变动单位，且须对齐价位")
	}
	t.FillTicks = fill
	c.Snapshot = s
	q, err := s.quote(c.input("open", price))
	if err != nil {
		return c, err
	}
	if q.Margin.Amount == "" {
		return c, dailyError(s.Day + " 保证金缺失 · " + q.Margin.Missing)
	}
	if q.Fee.Amount == "" {
		return c, dailyError(s.Day + " 开仓手续费缺失 · " + q.Fee.Missing)
	}
	// A day-only schedule must not be activated if tomorrow's closing
	// position would have no approved overnight basis.
	overnight, err := s.marginPerLot(c.overnight(price))
	if err != nil {
		return c, dailyError(s.Day + " 隔夜保证金缺失 · " + err.Error())
	}
	if overnight.Sign() <= 0 {
		return c, dailyError("隔夜保证金须为正数")
	}
	v := dailyRateView{dailyBinding: dailyBinding{s.Account, s.Contract, price}, Day: s.Day, Currency: s.Currency, Opening: minorDisplay(opening, s.Digits),
		RiskMargin: q.Margin.Amount, OpenFee: q.Fee.Amount, MarginSource: trialRateSource(q.Margin), FeeSource: trialRateSource(q.Fee)}
	if t.OpenFee, err = minorValue(q.Fee.Amount, s.Digits); err != nil {
		return c, err
	}
	if t.RiskMargin, err = minorValue(q.Margin.Amount, s.Digits); err != nil || t.RiskMargin <= 0 {
		return c, dailyError("每手保证金必须达到一个最小货币单位")
	}
	for _, action := range []string{"closeToday", "closeYesterday"} {
		in := c.input(action, price)
		quote, err := s.quote(in)
		if err != nil {
			return c, err
		}
		if quote.Fee.Amount == "" {
			if ratePick(s.Rules, in, "fee", true) != nil {
				return c, dailyError("缺少平仓费率累计依据，不能发布")
			}
			continue // Explicitly unavailable. No substitution of an opening rate.
		}
		n, err := minorValue(quote.Fee.Amount, t.Digits)
		if err != nil {
			return c, err
		}
		if action == "closeToday" {
			t.CloseToday = strconv.FormatInt(n, 10)
			v.CloseTodayFee = quote.Fee.Amount
		} else {
			t.CloseYesterday = strconv.FormatInt(n, 10)
			v.CloseYesterdayFee = quote.Fee.Amount
		}
	}
	// Trading identity includes actual parameters, day, account, instrument,
	// and immutable rate revisions. The later settlement mark is separate.
	h, err := fundDigest(s, t)
	if err != nil {
		return c, err
	}
	n, err := strconv.ParseUint(h[:15], 16, 64)
	if err != nil {
		return c, err
	}
	t.Version = strconv.FormatUint(n+1, 10)
	v.Version = t.Version
	c.View, c.Terms = v, t
	return c, nil
}

func compileDaily(ctx context.Context, tx pgx.Tx, d marketDates, b dailyBinding) (p dailyPair, err error) {
	defer func() { err = pricingError(err) }()
	if !idPattern.MatchString(b.Account) || !opsCode.MatchString(b.Contract) || !opsDecimal.MatchString(b.FillPrice) || rateNumber(b.FillPrice).Sign() <= 0 {
		return p, rollIssue{400, "请填写账户、合约及首次模拟成交价"}
	}
	venue, err := physicalMarket(ctx, tx, d.Market)
	if err != nil {
		return p, err
	}
	var tick, price, revision, lower, upper, available, currency, expires string
	var opening int64
	err = tx.QueryRow(ctx, `SELECT c.tick::text,coalesce(p.settlement::text,''),coalesce(p.version::text,''),coalesce(l.lowerlimit::text,''),coalesce(l.upperlimit::text,''),
 coalesce(f.available::text,''),u.currency,c.expires::text
 FROM manager_ops_contract c JOIN manager_ops_product u ON u.code=c.product
 JOIN manager_accounts a ON a.id=$1 AND a.status='正常'
 LEFT JOIN manager_fund_balances f ON f.account_id=a.id AND f.currency=u.currency
 LEFT JOIN manager_ops_price p ON p.contract=c.code AND p.day=$3::date
 LEFT JOIN manager_ops_rule l ON l.contract=c.code AND l.day=$3::date
 WHERE c.code=$2 AND u.market=$4 AND NOT EXISTS(SELECT FROM manager_ops_option WHERE contract=c.code)`, b.Account, b.Contract, d.Day, venue).Scan(&tick, &price, &revision, &lower, &upper, &available, &currency, &expires)
	if errors.Is(err, pgx.ErrNoRows) {
		return p, dailyError("请核对正常账户、市场与期货合约归属")
	}
	if err != nil {
		return p, err
	}
	if expires <= d.Next {
		return p, dailyError("连续模拟不支持进入到期日，请核对合约期限")
	}
	if price == "" {
		return p, dailyError("缺少 " + d.Day + " " + b.Contract + " 结算价")
	}
	if lower != "" && (rateNumber(price).Cmp(rateNumber(lower)) < 0 || rateNumber(price).Cmp(rateNumber(upper)) > 0) {
		return p, dailyError("结算价超出当日涨跌停范围")
	}
	// Each synthetic fill is exactly one lot. Before the owner starts
	// trading the next segment, check already-published limits for it too.
	var invalid bool
	if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_ops_rule
 WHERE contract=$1 AND day IN ($2::date,$3::date)
 AND (minlots>1 OR (day=$3::date AND $4::text::numeric NOT BETWEEN lowerlimit AND upperlimit)))`,
		b.Contract, d.Day, d.Next, price).Scan(&invalid); err != nil {
		return p, err
	}
	if invalid {
		return p, dailyError("当日或下一交易日不允许一手模拟成交，或下一交易日成交价越界")
	}
	if !opsDecimal.MatchString(tick) {
		return p, dailyError("合约最小变动单位超出范围")
	}
	if strings.Contains(tick, ".") {
		tick = strings.TrimRight(strings.TrimRight(tick, "0"), ".")
	}
	_, fraction, _ := strings.Cut(tick, ".")
	coef, e := minorValue(tick, len(fraction))
	if e != nil {
		return p, e
	}
	available, err = streamOpening(ctx, tx, d.Market, venue, b, currency, available)
	if err != nil {
		return p, err
	}
	var prior dailyPair
	err = tx.QueryRow(ctx, `SELECT basis FROM manager_daily_terms WHERE market=$1 AND following=$2::date`, d.Market, d.Day).Scan(&prior)
	if errors.Is(err, pgx.ErrNoRows) {
		s, e := loadRateSnapshot(ctx, tx, b.Account, b.Contract, d.Day)
		if e != nil {
			return p, e
		}
		if available == "" {
			return p, dailyError("缺少同币种资金簿，无法确定模拟起始本金")
		}
		opening, e = minorValue(available, s.Digits)
		if e != nil || opening <= 0 {
			return p, dailyError("请核对起始可用资金及币种精度")
		}
		p.Current, e = newDailyCard(s, b.FillPrice, coef, len(fraction), opening)
		if e != nil {
			return p, e
		}
		reserve, ok := p.Current.Terms.Reservation()
		if !ok || opening < reserve {
			return p, dailyError("初始可用不足一手保证金和最高已授权手续费")
		}
	} else if err != nil {
		return p, err
	} else {
		// The new day has already been trading under the previous receipt.
		// Never reselect its rules, fill price or initial balance from mutable data.
		p.Current = prior.Next
		opening = p.Current.Terms.Opening
	}
	if err = p.Current.mark(price, revision); err != nil {
		return p, err
	}
	next, e := loadRateSnapshot(ctx, tx, b.Account, b.Contract, d.Next)
	if e != nil {
		return p, e
	}
	if next.Currency != currency || next.Market != venue {
		return p, dailyError("合约参数发生变化")
	}
	if p.Next, err = newDailyCard(next, price, coef, len(fraction), opening); err != nil {
		return p, err
	}
	key := marketwire.Key{Current: p.Current.Terms, Following: p.Next.Terms, Day: d.Day, Next: d.Next}
	if !key.HasTerms() {
		return p, dailyError("交易所、币种、价位或合约乘数与已运行账簿不一致")
	}
	if lower != "" && (rateNumber(p.Current.View.FillPrice).Cmp(rateNumber(lower)) < 0 || rateNumber(p.Current.View.FillPrice).Cmp(rateNumber(upper)) > 0) {
		return p, dailyError("模拟成交价超出当日涨跌停范围")
	}
	return p, nil
}

func (s scheduleService) preview(c *gin.Context) {
	var in struct {
		Market, Day string
		Binding     dailyBinding
	}
	if !readBody(c, &in) {
		return
	}
	ctx := c.Request.Context()
	var out dailyPair
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		d, err := scheduleDates(ctx, tx, in.Market, in.Day)
		if err != nil {
			return err
		}
		out, err = compileDaily(ctx, tx, d, in.Binding)
		return err
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, out.view())
}

func verifyDailyPlan(ctx context.Context, tx pgx.Tx, v clockVersion) error {
	if v.Binding == nil {
		return nil
	}
	p, err := compileDaily(ctx, tx, v.marketDates, *v.Binding)
	if err != nil {
		return err
	}
	if v.Rates == nil || p.view() != *v.Rates {
		return dailyError("已批费率、资金或结算依据已变化，请重新预览并申请")
	}
	return nil
}
func refreshNextRates(ctx context.Context, tx pgx.Tx, r *clockRun) error {
	p, err := compileDaily(ctx, tx, r.marketDates, *r.Binding)
	if err != nil {
		var issue rollIssue
		if !errors.As(err, &issue) {
			return err
		}
		r.Detail = issue.reason
		return nil
	}
	view := p.view()
	r.Rates = &view
	r.Detail = ""
	return nil
}
func pinDaily(ctx context.Context, tx pgx.Tx, r clockRun) error {
	if r.Binding == nil || r.Rates == nil {
		return dailyError("请申请绑定及预览费率")
	}
	if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(hashtextextended($1,477))", r.Binding.Account); err != nil {
		return err
	}
	p, err := compileDaily(ctx, tx, r.marketDates, *r.Binding)
	if err != nil {
		return err
	}
	if p.view() != *r.Rates {
		return dailyError("费率、资金或结算价已变化，请重新申请计划")
	}
	// Only the first activation consumes the sampled opening budget.
	// A concurrent hold or debit must invalidate a stale repeatable-read
	// snapshot, while later cutoffs inherit the confirmed book.
	var existing bool
	if err = tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_daily_owners WHERE market=$1)", r.Market).Scan(&existing); err != nil {
		return err
	}
	if !existing {
		var one int
		err = tx.QueryRow(ctx, "SELECT 1 FROM manager_fund_balances WHERE account_id=$1 AND currency=$2 FOR UPDATE", r.Binding.Account, p.Current.Terms.Currency).Scan(&one)
		if err != nil {
			return err
		}
	}
	if !existing {
		venue, e := physicalMarket(ctx, tx, r.Market)
		if e != nil {
			return e
		}
		if venue == r.Market {
			if e = reserveCapital(ctx, tx, r.Binding.Account, p.Current.Terms.Currency, p.Current.View.Opening); e != nil {
				return e
			}
		}
	}
	if err = pinStream(ctx, tx, r.Market, *r.Binding); err != nil {
		return err
	}
	if _, err = tx.Exec(ctx, `INSERT INTO manager_revision_epochs(market) VALUES($1) ON CONFLICT DO NOTHING`, r.Market); err != nil {
		return err
	}
	_, err = tx.Exec(ctx, `INSERT INTO manager_daily_terms(run,market,day,following,basis) VALUES($1::text::bigint,$2,$3::date,$4::date,$5)`, r.ID, r.Market, r.Day, r.Next, p)
	return err
}
func readDaily(ctx context.Context, tx pgx.Tx, r clockRun) (pair dailyPair, err error) {
	err = tx.QueryRow(ctx, `SELECT basis FROM manager_daily_terms WHERE run=$1::text::bigint AND market=$2 AND day=$3::date AND following=$4::date`, r.ID, r.Market, r.Day, r.Next).Scan(&pair)
	if err == nil && (r.Rates == nil || pair.view() != *r.Rates) {
		err = dailyError("原执行批次的费率快照不匹配")
	}
	return
}
