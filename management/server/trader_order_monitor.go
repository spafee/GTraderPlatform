package main

import (
	"slices"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
)

// The desk appends one immutable row per verified change. Readers collapse
// the bounded history off the owner path, never reading a live bookOrder.
type orderPicture struct {
	Request   string `json:"request"`
	Row       int    `json:"row"`
	Trader    string `json:"trader"`
	Strategy  string `json:"strategy,omitempty"`
	Contract  string `json:"contract"`
	Counter   string `json:"counter,omitempty"`
	Currency  string `json:"currency,omitempty"`
	Direction string `json:"direction"`
	Price     string `json:"price"`
	Lots      int    `json:"lots"`
	Executed  int    `json:"executed"`
	Cancelled int    `json:"cancelled"`
	Working   int    `json:"working"`
	State     string `json:"state"`
	Reason    string `json:"reason,omitempty"`
	Margin    string `json:"margin,omitempty"`
	Fee       string `json:"fee,omitempty"`
	Held      string `json:"held,omitempty"`
}
type orderChange struct {
	account  string
	item     orderPicture
	previous *orderChange
	sequence int
}
type deskPicture struct {
	funds  []fundPicture
	latest *orderChange
	at     time.Time
}

func (d *traderDesk) captureOrder(o *bookOrder) {
	q, r := o.order, o.decision
	row := orderPicture{Request: o.request, Row: o.row, Trader: q.Trader, Strategy: q.Strategy, Contract: q.Contract, Counter: r.Counter, Currency: r.Quote.Currency, Direction: q.Direction, Price: q.Price, Lots: q.Lots, Executed: r.Executed, Cancelled: r.Cancelled, Working: r.Working, State: o.state(), Reason: r.Reason}
	if r.Token != "" {
		row.Margin = minorDisplay(r.filledMargin, r.Quote.Digits)
		row.Fee = minorDisplay(r.filledFee, r.Quote.Digits)
		held := int64(0)
		if r.Working > 0 {
			held = (r.margin - r.filledMargin) + (r.fee - r.filledFee)
		}
		row.Held = minorDisplay(held, r.Quote.Digits)
	}
	seq := 1
	if d.latest != nil {
		seq += d.latest.sequence
	}
	d.latest = &orderChange{q.Account, row, d.latest, seq}
}

const orderPageSize = 30

func (d *traderDesk) monitorOrders(c *gin.Context, s *deskPicture, id string) (gin.H, bool) {
	state := c.Query("state")
	filter := c.Query("filter")
	page, err := strconv.Atoi(c.DefaultQuery("page", "1"))
	if err != nil || page < 1 || page > 1+(4096-1)/orderPageSize || !slices.Contains([]string{"", "active", "working", "pending", "filled", "cancelled", "rejected"}, state) || filter != "" && !bindingCode.MatchString(filter) {
		fail(c, 400, "请核对委托状态、查询编号和页码")
		return nil, false
	}
	var head *orderChange
	version := d.epoch + "-0"
	if s != nil && s.latest != nil {
		head = s.latest
		version = d.epoch + "-" + strconv.Itoa(head.sequence)
	}
	if page > 1 && c.Query("snapshot") != version {
		fail(c, 409, "模拟委托已变化，请刷新快照后从第一页核对")
		return nil, false
	}
	type key struct {
		trader, request string
		row             int
	}
	seen := make(map[key]bool)
	items := make([]orderPicture, 0, orderPageSize)
	count := 0
	for e := head; e != nil; e = e.previous {
		if e.account != id {
			continue
		}
		r := e.item
		k := key{r.Trader, r.Request, r.Row}
		if seen[k] {
			continue
		}
		seen[k] = true
		if state != "" && state != r.State && !(state == "active" && r.Working > 0) {
			continue
		}
		if filter != "" && filter != r.Contract && filter != r.Trader && filter != r.Strategy && filter != r.Request && filter != r.Counter {
			continue
		}
		if count >= (page-1)*orderPageSize && len(items) < orderPageSize {
			items = append(items, r)
		}
		count++
	}
	result := gin.H{"orders": items, "total": count, "page": page, "size": orderPageSize, "snapshot": version}
	if s != nil {
		result["at"] = s.at
	}
	return result, true
}
