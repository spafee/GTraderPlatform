package main

import (
	"context"
	"errors"
	"math/big"
	"slices"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type familyOrder struct {
	mandateProbe
	MarketTop *marketTop `json:"marketTop,omitempty"`
	Top       *simTop    `json:"top,omitempty"`
	Batch     int        `json:"batch,omitempty"`
	Trader    string     `json:"trader"`
	Strategy  string     `json:"strategy,omitempty"`
	Price     string     `json:"price"`
	Lots      int        `json:"lots"`
	Filled    int        `json:"filled"`
	Cancel    bool       `json:"cancel"`
}

type familyDecision struct {
	LotPolicy          *marketLotReceipt   `json:"lotPolicy,omitempty"`
	MasterScope        *masterScopeReceipt `json:"masterScope,omitempty"`
	RiskChecks         []deskRiskCheck     `json:"riskChecks,omitempty"`
	IOCPrice           string              `json:"iocPrice,omitempty"`
	observed           bool
	ownerStatus        int64
	Caps               *quantityLimits `json:"caps,omitempty"`
	Before             *quantityUsage  `json:"before,omitempty"`
	Released           string          `json:"released,omitempty"`
	Realized           string          `json:"realized,omitempty"`
	released, realized int64
	Batch              int        `json:"batch"`
	Strategy           string     `json:"strategy,omitempty"`
	Executed           int        `json:"executed"`
	Cancelled          int        `json:"cancelled"`
	Working            int        `json:"working"`
	Position           int64      `json:"position"`
	Account            string     `json:"account"`
	Reason             string     `json:"reason"`
	Master             string     `json:"master"`
	Counter            string     `json:"counter"`
	Vendor             string     `json:"vendor"`
	CounterVersion     int64      `json:"counterVersion"`
	Grant              string     `json:"grant"`
	Receipt            string     `json:"receipt"`
	Revision           int64      `json:"revision"`
	FundVersion        int64      `json:"fundVersion"`
	Quote              rateResult `json:"quote"`
	Token              string     `json:"token"`
	Remaining          string     `json:"remaining"`
	FamilyRemaining    string     `json:"familyRemaining"`
	FilledMargin       string     `json:"filledMargin"`
	FilledFee          string     `json:"filledFee"`

	snapshot                                                      rateSnapshot
	ticks, available, total, margin, fee, filledMargin, filledFee int64
}

func (a accounts) familyAdmission(c *gin.Context)    { a.admitBatch(c, nil) }
func (d *traderDesk) traderAdmission(c *gin.Context) { d.accounts.admitBatch(c, d) }
func (a accounts) admitBatch(c *gin.Context, desk *traderDesk) {
	var req struct {
		Orders []familyOrder `json:"orders"`
	}
	if !readBody(c, &req) {
		return
	}
	if len(req.Orders) < 1 || len(req.Orders) > 64 {
		fail(c, 400, "一次联验合计限 1 至 64 笔")
		return
	}
	points := marketHistory{}
	last := 0
	for i := range req.Orders {
		q := &req.Orders[i]
		if q.Batch == 0 {
			q.Batch = 1 // Original single-batch requests.
		}
		if q.Batch < last || q.Batch > last+1 {
			fail(c, 400, "批次须从 1 开始，按顺序连续排列")
			return
		}
		last = q.Batch
		if !q.resolveMarketOrder() || !points.advance(*q) {
			fail(c, 400, "市价单须提供一秒内有效且序号递增的模拟盘口，不得指定限价、成交或撤余")
			return
		}
		if q.Top != nil && (desk == nil || len(req.Orders) != 1 || !q.validTop()) {
			fail(c, 400, "盘口联验仅支持交易员单笔策略开仓，须核对连续行情、时间及买卖盘，不得预填成交或撤单")
			return
		}
		if !q.validate() || q.Action != "order" || !bindingCode.MatchString(q.Trader) ||
			q.Strategy != "" && (q.Mode != "strategy" || !bindingCode.MatchString(q.Strategy)) ||
			!opsDecimal.MatchString(q.Price) || rateNumber(q.Price).Sign() <= 0 || q.Lots < 1 || q.Lots > 999999999 ||
			q.Filled < 0 || q.Filled > q.Lots || q.Cancel && q.Filled == q.Lots ||
			q.At != req.Orders[0].At || q.Day != req.Orders[0].Day {
			fail(c, 400, "请核对同一交易日、时刻、交易员、价格及手数，全部成交不能再撤余")
			return
		}
	}
	ctx := c.Request.Context()
	var ticket bookTicket
	if desk != nil {
		if c.GetHeader("X-Trading-Book") != desk.epoch || !bindingCode.MatchString(c.GetHeader("X-Order-Request")) {
			fail(c, 409, "请核对交易员登录返回的账簿编号及委托请求编号")
			return
		}
		if !desk.mu.TryLock() {
			fail(c, 429, "离线模拟忙，本次未接收")
			return
		}
		defer desk.mu.Unlock()
		ticket = desk.ticket(req.Orders, c.GetHeader("X-Order-Request"))
	}
	rows := make([]familyDecision, len(req.Orders))
	err := pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		p := actor(c)
		if desk != nil {
			var e error
			p, e = desk.traderScope(ctx, tx, c.GetHeader("Authorization"))
			if e != nil {
				return e
			}
			for _, order := range req.Orders {
				if order.Trader != p.Username || !slices.Contains(p.Accounts, order.Account) || order.Day != tradeDay {
					return errScope
				}
			}
			if ticket.prior != nil {
				if ticket.prior.digest != ticket.digest {
					return bookConflict("同一请求编号的委托内容不一致")
				}
				return nil
			}
		}
		var master, currency string
		for i, q := range req.Orders {
			r := &rows[i]
			r.Account, r.Batch, r.Strategy = q.Account, q.Batch, q.Strategy
			reason, err := q.compile(ctx, tx, p, r, desk)
			if err != nil {
				var problem rateIssue
				if errors.As(err, &problem) || errors.Is(err, errCurrencyRule) {
					reason = err.Error()
				} else {
					return err
				}
			}
			r.Reason = reason
			if reason != "" {
				continue
			}
			if master != "" && (master != r.Master || currency != r.Quote.Currency) {
				return mandateError("同一批次只可使用同一主账户和币种")
			}
			master, currency = r.Master, r.Quote.Currency
		}
		if desk != nil && master != "" {
			return desk.prepare(ctx, tx, &ticket, master, currency, req.Orders, rows)
		}
		return nil
	})
	var conflict bookConflict
	if errors.As(err, &conflict) {
		fail(c, 409, conflict.Error())
		return
	}
	if errors.Is(err, errTraderLogin) {
		fail(c, 401, "交易登录已失效，请重新登录")
		return
	}
	if err != nil {
		mandateFailure(c, err)
		return
	}
	if desk != nil {
		desk.submit(c, ticket, req.Orders, rows)
		return
	}
	// Release the database snapshot before starting the isolated memory owner.
	if err = runFamily(ctx, req.Orders, rows); err != nil {
		fail(c, 503, "离线核心不可用或回执不完整，本批无有效结果")
		return
	}
	c.JSON(200, gin.H{"orders": rows, "offline": true})
}

func (q familyOrder) compile(ctx context.Context, tx pgx.Tx, p principal, r *familyDecision, desk *traderDesk) (string, error) {
	status, versions, err := tradingVersions(ctx, tx, p, q.Account)
	if err != nil {
		return "", err
	}
	var bound bool
	err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_account_traders t JOIN manager_accounts a ON a.id=t.account_id WHERE t.account_id=$1 AND t.trader=$2 AND a.purpose='交易账户')`, q.Account, q.Trader).Scan(&bound)
	if err != nil {
		return "", err
	}
	if !bound {
		return "交易员未绑定该交易账户", nil
	}
	g, err := currentMandate(ctx, tx, q.Account, q.Day)
	if err != nil {
		return "", err
	}
	if msg, e := q.evaluateWithMaster(ctx, tx, status, g, r); msg != "" || e != nil {
		return msg, e
	}
	if !versions.accepts(g) {
		return "缺少授权回执或账户版本已变更，请重新核对授权", nil
	}
	r.Revision, r.Grant, r.Receipt = versions.current, g.ID, g.Receipt
	if g.Policy.quantityLimits != (quantityLimits{}) {
		if _, e := g.Policy.numbers(); e != nil {
			return "", e
		}
		r.Caps = &g.Policy.quantityLimits
	}
	if q.OrderType != "limit" && q.OrderType != "market" && (q.OrderType != "condition" || !q.validTop()) {
		return "条件限价单须提供策略盘口", nil
	}
	if q.Offset == "close" && !g.Policy.grants("closeToday") {
		return "仅有今仓，须同时授予平今权限", nil
	}
	if q.Offset == "close" && !g.Policy.grants("todayFirst") {
		return "普通平仓未核准优先平今，请指定平今", nil
	}
	s, err := loadRateSnapshot(ctx, tx, q.Account, q.Contract, q.Day)
	if err != nil {
		return "", err
	}
	// Keep the verified denomination even when routing, risk or lot checks
	// reject before pricing. Never backfill earlier denials from live data.
	r.Quote.Currency, r.Quote.Digits = s.Currency, s.Digits
	route, err := resolveMarket(ctx, tx, q.Account, s.Market)
	if err != nil {
		return "", err
	}
	if route.Denial != "" {
		return route.Denial, nil
	}
	r.Master, r.Counter = route.Master, route.Counter
	if reason, e := q.deskControls(ctx, tx, s.Currency, s.Digits, desk, r); e != nil || reason != "" {
		return reason, e
	}
	var bid, ask *string
	if q.MarketTop != nil {
		bid, ask = &q.MarketTop.Bid, &q.MarketTop.Ask
	}
	var tick string
	var cap marketLotReceipt
	var valid bool
	err = tx.QueryRow(ctx, `SELECT a.vendor,a.version,c.tick::text,coalesce(m.id::text,''),coalesce(to_char(m.day,'YYYY-MM-DD'),''),coalesce(m.lots,0),
   NOT EXISTS(SELECT FROM manager_ops_option WHERE contract=c.code)
   AND l.contract IS NOT NULL AND $5 BETWEEN l.minlots AND l.maxlots AND $3::text::numeric>=l.lowerlimit
   AND $3::text::numeric<=l.upperlimit
   AND ($6::text IS NULL OR ($6::text::numeric>=l.lowerlimit AND $7::text::numeric<=l.upperlimit))
   FROM manager_counter_accounts a CROSS JOIN manager_ops_contract c
   LEFT JOIN manager_ops_rule l ON l.contract=c.code AND l.day=$4::date
   LEFT JOIN LATERAL (SELECT id,day,amount::int AS lots FROM manager_market_rules
    WHERE setting='maxLots' AND market=$8 AND day<=$4::date AND state='approved' ORDER BY day DESC,id DESC LIMIT 1) m ON true
   WHERE a.code=$1 AND a.enabled AND c.code=$2`, route.Counter, q.Contract, q.Price, q.Day, q.Lots, bid, ask, s.Market).Scan(&r.Vendor, &r.CounterVersion, &tick, &cap.ID, &cap.Day, &cap.Lots, &valid)
	if err != nil {
		return "", err
	}
	if cap.ID != "" {
		cap.Market = s.Market
		r.LotPolicy = &cap
		if cap.Lots > 0 && q.Lots > cap.Lots {
			return "超过市场单笔手数上限", nil
		}
	}
	step := rateNumber(tick)
	if !valid || step.Sign() <= 0 {
		return "请核对期货合约、当日交易规则、价格和手数范围", nil
	}
	if q.MarketTop != nil {
		if !q.MarketTop.aligned(step) {
			return "盘口不符合最小变动价位或超出范围", nil
		}
		r.IOCPrice = q.Price
	}
	ticks := new(big.Rat).Quo(rateNumber(q.Price), step)
	if !ticks.IsInt() || !ticks.Num().IsInt64() {
		return "委托价格不符合最小变动价位或超出范围", nil
	}
	r.ticks = ticks.Num().Int64()
	r.snapshot = s
	in := q.rateTrial(q.Lots)
	r.Quote, err = q.orderQuote(s, in)
	if err != nil {
		return "", err
	}
	if q.unitValue(*r) == 0 {
		return "每手合约价值超出币种精度或金额范围", nil
	}
	if reason := r.amounts(r.Quote, false, q.closing()); reason != "" {
		return reason, nil
	}
	if q.Filled > 0 {
		in.Lots = q.Filled
		filled, e := q.orderQuote(s, in)
		if e != nil {
			return "", e
		}
		if reason := r.amounts(filled, true, q.closing()); reason != "" {
			return reason, nil
		}
		r.FilledMargin, r.FilledFee = filled.Margin.Amount, filled.Fee.Amount
	}
	return r.budget(ctx, tx, q.Day)
}

func (r *familyDecision) amounts(v rateResult, fill, closing bool) string {
	if v.Margin.Missing != "" {
		return v.Margin.Missing
	}
	if v.Fee.Missing != "" {
		return v.Fee.Missing
	}
	m, e := minorValue(v.Margin.Amount, v.Digits)
	f, h := minorValue(v.Fee.Amount, v.Digits)
	if e != nil || h != nil || m < 0 || (m == 0) != closing || f < 0 || m > 1<<63-1-f {
		return "无法确定正保证金及有效手续费"
	}
	if fill {
		if m > r.margin || f > r.fee {
			return "成交费用或保证金超过预占"
		}
		r.filledMargin, r.filledFee = m, f
	} else {
		r.margin, r.fee = m, f
	}
	return ""
}

// Allocation is an actual debit/credit. Sum net books exactly once, including
// negative balances. Principal tied to daily ledgers is not free capacity.
func (r *familyDecision) budget(ctx context.Context, tx pgx.Tx, day string) (string, error) {
	var account, total string
	var complete bool
	err := tx.QueryRow(ctx, `SELECT coalesce(max(b.version) FILTER(WHERE a.id=$1),0),
 coalesce(max(b.available-b.allocated) FILTER(WHERE a.id=$1),0)::text,
 coalesce(sum(b.available-b.allocated),0)::text,
 bool_or(a.id=$2) AND bool_and(b.account_id IS NOT NULL AND b.day=$4::date)
 FROM manager_accounts a LEFT JOIN manager_fund_balances b ON b.account_id=a.id AND b.currency=$3
 WHERE (a.id=$2 OR a.parent_id=$2) AND a.purpose='交易账户' AND a.status<>'已销户'`, r.Account, r.Master, r.Quote.Currency, day).Scan(&r.FundVersion, &account, &total, &complete)
	if err != nil {
		return "", err
	}
	if !complete || r.FundVersion == 0 {
		return "主子账户同币种资金缺失或交易日不一致", nil
	}
	a, e := minorValue(account, r.Quote.Digits)
	t, h := minorValue(total, r.Quote.Digits)
	if e != nil || h != nil {
		return "可用资金精度或范围无效", nil
	}
	r.available, r.total = max(a, 0), max(t, 0)
	return "", nil
}

func (q familyOrder) rateTrial(lots int) rateTrial {
	in := trialRateInput(q.Account, q.Contract, q.Day, q.Price, "多", lots)
	if q.closing() {
		in.Action = "closeToday"
	}
	if (q.Direction == "sell") != q.closing() {
		in.Side = "short"
	}
	if q.Overnight {
		in.Holding = "night"
	}
	if q.Purpose != "speculation" {
		in.Hedge = q.Purpose
	}
	return in
}

// A close reserves the current close-today fee, not a second position margin.
func (q familyOrder) orderQuote(s rateSnapshot, in rateTrial) (rateResult, error) {
	if !q.closing() {
		return s.quote(in)
	}
	out := rateResult{rateContract: s.rateContract, Digits: s.Digits, Rounding: s.Rounding}
	if err := s.check(in); err != nil {
		return out, err
	}
	out.Margin.Amount = minorDisplay(0, s.Digits)
	var err error
	out.Fee, _, err = quoteRate(s.Rules, in, "fee", rateNotional(in.Price, in.Lots, s.Multiplier), s.Digits, s.Rounding)
	return out, err
}
