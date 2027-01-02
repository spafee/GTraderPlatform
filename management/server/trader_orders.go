package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"slices"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// The original admission receipt is immutable. This view advances only
// on independently reconciled reports for the same private reservation.
type bookOrder struct {
	book               *traderBook
	request            string
	row                int
	order              familyOrder
	decision           familyDecision
	pending, confirmed bool
}
type orderControl struct {
	Strategy string `json:"strategy"`
	Action   string `json:"action"`
	Request  string `json:"request"`
	Row      int    `json:"row"`
	Filled   *int   `json:"filled"`
	Offset   int    `json:"offset"`
}
type orderView struct {
	familyDecision
	Request string      `json:"request"`
	Row     int         `json:"row"`
	Order   familyOrder `json:"order"`
	State   string      `json:"state"`
	Frozen  bool        `json:"frozen"`
}

func (o *bookOrder) view() orderView {
	b := o.book
	r := o.decision
	r.Position = b.check.positions[[2]string{r.Account, o.order.Contract}]
	r.Remaining = minorDisplay(b.check.remaining[r.Account], b.digits)
	r.FamilyRemaining = minorDisplay(b.check.family, b.digits)
	return orderView{r, o.request, o.row, o.order, o.state(), b.frozen || b.stopped()}
}
func (o *bookOrder) state() string {
	r := o.decision
	if r.Token == "" {
		return "rejected"
	}
	state := "working"
	switch {
	case o.pending:
		state = "pending"
	case r.Cancelled > 0:
		state = "cancelled"
	case r.Executed == o.order.Lots:
		state = "filled"
	}
	return state
}

func (d *traderDesk) traderOrders(c *gin.Context) {
	var q orderControl
	if !readBody(c, &q) {
		return
	}
	filled := 0
	if q.Filled != nil {
		filled = *q.Filled
	}
	validRef := q.Request != "" && bindingCode.MatchString(q.Request)
	validRow := q.Row > 0 && q.Row <= 64
	query := q.Action == "query" && filled == 0 && q.Offset >= 0 && ((q.Request == "" && q.Row == 0) || (validRef && (q.Row == 0 || validRow) && q.Offset == 0))
	cancel := q.Action == "cancel" && filled == 0
	confirm := q.Action == "confirm" && q.Filled != nil && filled >= 0 && filled < 1000000000
	fill := q.Action == "fill" && filled > 0 && filled < 1000000000
	if q.Strategy != "" && (!query || !bindingCode.MatchString(q.Strategy)) || !query && !(validRef && validRow && q.Offset == 0 && (cancel || confirm || fill)) {
		fail(c, 400, "请核对操作、原请求编号、行号和模拟成交手数")
		return
	}
	if c.GetHeader("X-Trading-Book") != d.epoch {
		fail(c, 409, "模拟账簿已变化")
		return
	}
	if !d.mu.TryLock() {
		fail(c, 429, "模拟忙，本次未受理")
		return
	}
	defer d.mu.Unlock()
	ctx := c.Request.Context()
	var p principal
	err := pgx.BeginTxFunc(ctx, d.db, pgx.TxOptions{AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var e error
		p, e = d.traderScope(ctx, tx, c.GetHeader("Authorization"))
		return e
	})
	if errors.Is(err, errTraderLogin) {
		fail(c, 401, "交易登录已失效")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	items := []orderView{}
	replay, more := false, false
	skip := q.Offset
	for _, o := range d.orders {
		if o.order.Trader != p.Username || !slices.Contains(p.Accounts, o.order.Account) || o.order.Day != tradeDay ||
			q.Strategy != "" && o.order.Strategy != q.Strategy || q.Request != "" && q.Request != o.request || q.Row != 0 && q.Row != o.row {
			continue
		}
		if skip > 0 {
			skip--
			continue
		}
		if len(items) == 64 {
			more = true
			break
		}
		if q.Action != "query" {
			defer d.publishFunds()
			if !d.reportRoom(o, q.Action, filled) {
				fail(c, 409, "模拟交接容量不足，保留原冻结")
				return
			}
			replay, err = o.report(q.Action, filled)
			var conflict bookConflict
			if errors.As(err, &conflict) {
				fail(c, 409, conflict.Error())
				return
			}
			if err != nil {
				o.book.freeze()
				fail(c, 503, "模拟回执未决，保留冻结，禁止重发")
				return
			}
		}
		view := o.view()
		if q.Action != "query" && !replay {
			d.captureOrder(o)
		}
		if d.journal != nil && q.Action != "query" && !replay {
			body, e := json.Marshal(view)
			if e != nil {
				o.book.freeze()
				internal(c, e)
				return
			}
			d.journal.Events = append(d.journal.Events, deskEvent{Request: o.request, Trader: o.order.Trader, Row: o.row, Action: q.Action, Filled: filled, Expected: body})
		}
		items = append(items, view)
	}
	if q.Request != "" && len(items) == 0 {
		fail(c, 404, "未找到可操作的委托")
		return
	}
	c.JSON(200, gin.H{"book": d.epoch, "request": q.Request, "orders": items, "offline": true, "replay": replay, "more": more})
}

func (o *bookOrder) repeatReport(action string, filled int) bool {
	return action == "cancel" && (o.pending || o.confirmed) ||
		action == "confirm" && o.confirmed && filled == o.decision.Executed ||
		action == "fill" && filled == o.decision.Executed && filled > 0
}

// Only this simulation endpoint can drive a synthetic confirmation. It
// cannot change a real counter order, balance or position.
func (o *bookOrder) report(action string, filled int) (bool, error) {
	b, r := o.book, o.decision
	// Both fill and confirm name cumulative quantities. Never add a
	// duplicate receipt twice or reprice an earlier execution.
	if o.repeatReport(action, filled) {
		return true, nil
	}
	if action == "cancel" {
		filled = r.Executed
	}
	if r.Working == 0 || filled < r.Executed || filled > o.order.Lots || action == "confirm" && (!o.pending || filled == o.order.Lots) {
		return false, bookConflict("原单状态或累计成交手数不匹配")
	}
	if b.frozen {
		return false, errFamilyReceipt
	}
	if b.stopped() {
		return false, bookConflict("模拟核心已停止，保留原占用，须交接核对")
	}
	intermediate := action == "fill" && filled < o.order.Lots
	if intermediate && b.partials >= bookPartialFills {
		return false, bookConflict("中间成交回报已达上限，仍可全部成交或撤余")
	}
	phase := 1
	release := int64(0)
	delta := int64(filled - r.Executed)
	if delta > 0 {
		quote, err := o.order.orderQuote(r.snapshot, o.order.rateTrial(filled))
		if err != nil || r.amounts(quote, true, o.order.closing()) != "" || r.filledMargin < o.decision.filledMargin || r.filledFee < o.decision.filledFee ||
			filled == o.order.Lots && (r.margin != r.filledMargin || r.fee != r.filledFee) {
			return false, bookConflict("按原单费率无法核对累计成交金额")
		}
		r.FilledMargin, r.FilledFee = quote.Margin.Amount, quote.Fee.Amount
		r.Executed = filled
		r.Working = o.order.Lots - filled
	}
	switch action {
	case "confirm":
		phase = 2
		release = (r.margin - r.filledMargin) + (r.fee - r.filledFee)
		r.Cancelled, r.Working = r.Working, 0
	case "fill":
		phase = 3
	case "cancel":
	default:
		return false, bookConflict("未知回报")
	}
	acct, trader, contract := b.ids[r.Account], b.ids[o.order.Trader], b.ids[o.order.Contract]
	input := fmt.Sprintln(b.ids[b.master], -1, r.Token, acct, trader, contract, phase, filled, r.filledMargin, r.filledFee)
	out, err := b.exchange(input, 1)
	if err != nil {
		return false, err
	}
	key := [2]string{r.Account, o.order.Contract}
	if o.order.Direction == "sell" {
		delta = -delta
	}
	margin, pnl, err := b.check.inventory.settle(o.order, &r, o.decision.Executed, o.decision.filledMargin, phase == 2)
	if err != nil {
		return false, err
	}
	remaining, ok := checkedCash(b.check.remaining[r.Account], margin, pnl, release)
	family, valid := checkedCash(b.check.family, margin, pnl, release)
	if !ok || !valid {
		return false, errFamilyReceipt
	}
	position := b.check.positions[key] + delta
	expected := fmt.Sprintln("cancel", r.Token, phase, acct, trader, contract, b.ids[r.Counter], r.CounterVersion, r.Executed, r.Cancelled, r.Working, position, remaining, family, margin, pnl)
	if out.String() != expected {
		return false, errFamilyReceipt
	}
	if b.check.releaseQuantity(o.order, r.Executed-o.decision.Executed, r.Cancelled) != nil {
		return false, errFamilyReceipt
	}
	b.check.remaining[r.Account], b.check.family, b.check.positions[key] = remaining, family, position
	b.check.working += int64(r.Working - o.decision.Working)
	if err := b.verifyCut(out.cut); err != nil {
		return false, err
	}
	if intermediate {
		b.partials++
	}
	if delta != 0 {
		b.rememberQuote(o.order, r, true)
	}
	o.pending, o.confirmed, o.decision = (phase == 1 || o.pending) && r.Working > 0, phase == 2, r
	return false, nil
}
