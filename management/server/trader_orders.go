package main

import (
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
	Action  string `json:"action"`
	Request string `json:"request"`
	Row     int    `json:"row"`
	Filled  *int   `json:"filled"`
	Offset  int    `json:"offset"`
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
	select {
	case <-b.done:
		if !b.frozen {
			b.freeze()
		}
	default:
	}
	r := o.decision
	r.Position = b.check.positions[[2]string{r.Account, o.order.Contract}]
	r.Remaining = minorDisplay(b.check.remaining[r.Account], b.digits)
	r.FamilyRemaining = minorDisplay(b.check.family, b.digits)
	state := "working"
	switch {
	case o.pending:
		state = "pending"
	case r.Cancelled > 0:
		state = "cancelled"
	case r.Executed == o.order.Lots:
		state = "filled"
	}
	return orderView{r, o.request, o.row, o.order, state, b.frozen}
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
	if !query && !(validRef && validRow && q.Offset == 0 && (cancel || confirm)) {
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
		p, e = traderScope(ctx, tx, c.GetHeader("Authorization"))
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
			q.Request != "" && q.Request != o.request || q.Row != 0 && q.Row != o.row {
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
			replay, err = o.cancel(q.Action, filled)
			var conflict bookConflict
			if errors.As(err, &conflict) {
				fail(c, 409, conflict.Error())
				return
			}
			if err != nil {
				o.book.freeze()
				fail(c, 503, "撤单回执未决，保留冻结，禁止重发")
				return
			}
		}
		items = append(items, o.view())
	}
	if q.Request != "" && len(items) == 0 {
		fail(c, 404, "未找到可操作的委托")
		return
	}
	c.JSON(200, gin.H{"book": d.epoch, "request": q.Request, "orders": items, "offline": true, "replay": replay, "more": more})
}

// Only this simulation endpoint can drive a synthetic confirmation. It
// cannot change a real counter order, balance or position.
func (o *bookOrder) cancel(action string, filled int) (bool, error) {
	b, r := o.book, o.decision
	if action == "cancel" && (o.pending || o.confirmed) || action == "confirm" && o.confirmed && filled == r.Executed {
		return true, nil
	}
	if r.Working == 0 || filled >= r.Working || action == "confirm" && !o.pending {
		return false, bookConflict("原单状态或撤余数量不匹配")
	}
	if b.frozen {
		return false, errFamilyReceipt
	}
	phase := 1
	release := int64(0)
	if action == "confirm" {
		phase = 2
		if filled > 0 {
			quote, err := r.snapshot.quote(o.order.rateTrial(filled))
			if err != nil || r.amounts(quote, true) != "" {
				return false, bookConflict("按原单费率无法核对成交金额")
			}
			r.FilledMargin, r.FilledFee = quote.Margin.Amount, quote.Fee.Amount
		}
		release = (r.margin - r.filledMargin) + (r.fee - r.filledFee)
		r.Executed = filled
		r.Cancelled = r.Working - filled
		r.Working = 0
	}
	acct, trader, contract := b.ids[r.Account], b.ids[o.order.Trader], b.ids[o.order.Contract]
	input := fmt.Sprintln(b.ids[b.master], -1, r.Token, acct, trader, contract, phase, filled, r.filledMargin, r.filledFee)
	out, err := b.exchange(input, 1)
	if err != nil {
		return false, err
	}
	key := [2]string{r.Account, o.order.Contract}
	delta := int64(filled)
	if o.order.Direction == "sell" {
		delta = -delta
	}
	remaining := b.check.remaining[r.Account] + release
	family := b.check.family + release
	position := b.check.positions[key] + delta
	expected := fmt.Sprintln("cancel", r.Token, phase, acct, trader, contract, b.ids[r.Counter], r.CounterVersion, r.Executed, r.Cancelled, r.Working, position, remaining, family)
	if out.String() != expected {
		return false, errFamilyReceipt
	}
	b.check.remaining[r.Account], b.check.family, b.check.positions[key] = remaining, family, position
	o.pending, o.confirmed, o.decision = phase == 1, phase == 2, r
	return false, nil
}
