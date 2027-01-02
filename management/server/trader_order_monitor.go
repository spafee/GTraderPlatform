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
	Caps      *quantityLimits    `json:"caps,omitempty"`
	Before    *quantityUsage     `json:"before,omitempty"`
	Offset    string             `json:"offset"`
	Released  string             `json:"released,omitempty"`
	Realized  string             `json:"realized,omitempty"`
	Evidence  *admissionEvidence `json:"evidence,omitempty"`
	Request   string             `json:"request"`
	Row       int                `json:"row"`
	Trader    string             `json:"trader"`
	Strategy  string             `json:"strategy,omitempty"`
	Contract  string             `json:"contract"`
	Counter   string             `json:"counter,omitempty"`
	Currency  string             `json:"currency,omitempty"`
	Direction string             `json:"direction"`
	Overnight bool               `json:"overnight"`
	OrderType string             `json:"orderType"`
	Price     string             `json:"price"`
	Lots      int                `json:"lots"`
	Executed  int                `json:"executed"`
	Cancelled int                `json:"cancelled"`
	Working   int                `json:"working"`
	State     string             `json:"state"`
	Reason    string             `json:"reason,omitempty"`
	Margin    string             `json:"margin,omitempty"`
	Fee       string             `json:"fee,omitempty"`
	Held      string             `json:"held,omitempty"`
}

// One immutable entry per verified quote, including quiet observations.
// Tick values are strings so browser clients do not round 64-bit integers.
type signalPicture struct {
	Conditional bool   `json:"conditional"`
	Request     string `json:"request"`
	Trader      string `json:"trader"`
	Strategy    string `json:"strategy"`
	Contract    string `json:"contract"`
	Counter     string `json:"counter"`
	Direction   string `json:"direction"`
	Sequence    int    `json:"sequence"`
	At          string `json:"at"`
	Exchange    string `json:"exchange"`
	Received    string `json:"received"`
	Bid         string `json:"bid"`
	Ask         string `json:"ask"`
	BidLots     string `json:"bidLots"`
	AskLots     string `json:"askLots"`
	Threshold   string `json:"threshold"`
	Result      string `json:"result"`
	Reason      string `json:"reason,omitempty"`
}

type orderChange struct {
	signal   *signalPicture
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
	row := orderPicture{Offset: q.Offset, Released: r.Released, Realized: r.Realized, Request: o.request, Row: o.row, Trader: q.Trader, Strategy: q.Strategy, Contract: q.Contract, Counter: r.Counter, Currency: r.Quote.Currency, Direction: q.Direction, Overnight: q.Overnight, OrderType: q.OrderType, Price: q.Price, Lots: q.Lots, Executed: r.Executed, Cancelled: r.Cancelled, Working: r.Working, State: o.state(), Reason: r.Reason}
	if r.Before != nil {
		row.Before = r.Before
		row.Caps = r.Caps
	}
	if r.Token != "" {
		row.Evidence = originalEvidence(q, r)
		row.Margin = minorDisplay(r.filledMargin, r.Quote.Digits)
		row.Fee = minorDisplay(r.filledFee, r.Quote.Digits)
		held := int64(0)
		if r.Working > 0 {
			held = (r.margin - r.filledMargin) + (r.fee - r.filledFee)
		}
		row.Held = minorDisplay(held, r.Quote.Digits)
	}
	d.appendChange(&orderChange{account: q.Account, item: row})
}

func (d *traderDesk) captureSignal(request string, q familyOrder, r familyDecision) {
	t := *q.Top
	result := "admitted"
	if r.observed {
		result = "quiet"
	} else if r.Token == "" {
		result = "denied"
	}
	s := &signalPicture{Conditional: q.OrderType == "condition", Request: request, Trader: q.Trader, Strategy: q.Strategy, Contract: q.Contract,
		Counter: r.Counter, Direction: q.Direction, Sequence: t.Sequence, At: q.At, Exchange: t.Exchange, Received: t.Received,
		Bid: strconv.FormatInt(t.Bid, 10), Ask: strconv.FormatInt(t.Ask, 10), BidLots: strconv.Itoa(t.BidLots), AskLots: strconv.Itoa(t.AskLots),
		Threshold: strconv.FormatInt(r.ticks, 10), Result: result, Reason: r.Reason}
	d.appendChange(&orderChange{account: q.Account, signal: s})
}

func (d *traderDesk) appendChange(change *orderChange) {
	seq := 1
	if d.latest != nil {
		seq += d.latest.sequence
	}
	change.previous, change.sequence = d.latest, seq
	d.latest = change
}

const orderPageSize = 30

func (d *traderDesk) monitorOrders(c *gin.Context, s *deskPicture, id string) (gin.H, bool) {
	pin, trader, contract, currency := c.Query("pin"), c.Query("trader"), c.Query("contract"), c.Query("currency")
	market, product := c.Query("market"), c.Query("product")
	counter, versionFilter := c.Query("counter"), c.Query("counterVersion")
	if (counter != "" || versionFilter != "" || market != "" || product != "") && (pin == "" || !bindingCode.MatchString(counter) || versionFilter == "" || currency == "") {
		fail(c, 400, "请核对快照、柜台和柜台版本")
		return nil, false
	}
	if pin != "" {
		if !actor(c).Can("risk.read") {
			fail(c, 403, "需要风险查询权限")
			return nil, false
		}
		if pin != d.pictureID(s) {
			fail(c, 409, "风险快照已变化，请返回主账户刷新")
			return nil, false
		}
		if trader == "" || contract == "" || c.Query("state") == "signals" {
			fail(c, 400, "请核对交易员及合约")
			return nil, false
		}
	} else if trader != "" || contract != "" || currency != "" || c.Query("view") != "" {
		fail(c, 400, "缺少风险快照或视图无效")
		return nil, false
	}
	state := c.Query("state")
	filter := c.Query("filter")
	maxRows := 4096
	// Eight books, each with 256 initial and terminal fills and 256 intermediate reports.
	if state == "executions" {
		maxRows = 8 * 3 * 256
	}
	page, err := strconv.Atoi(c.DefaultQuery("page", "1"))
	if err != nil || page < 1 || page > 1+(maxRows-1)/orderPageSize || !slices.Contains([]string{"", "active", "working", "pending", "filled", "cancelled", "rejected", "signals", "executions"}, state) || filter != "" && !bindingCode.MatchString(filter) {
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
	observations := make([]*signalPicture, 0)
	var history []*orderChange
	count := 0
	for e := head; e != nil; e = e.previous {
		if e.account != id {
			continue
		}
		if state == "signals" {
			r := e.signal
			if r == nil || filter != "" && filter != r.Contract && filter != r.Trader && filter != r.Strategy && filter != r.Request && filter != r.Counter {
				continue
			}
			if count >= (page-1)*orderPageSize && len(observations) < orderPageSize {
				observations = append(observations, r)
			}
			count++
			continue
		}
		if e.signal != nil {
			continue
		}
		r := e.item
		k := key{r.Trader, r.Request, r.Row}
		if state != "executions" && seen[k] {
			continue
		}
		seen[k] = true
		if pin != "" && (r.Trader != trader || r.Contract != contract || r.Currency != currency) {
			continue
		}
		if counter != "" && (r.Counter != counter || r.Evidence == nil || r.Evidence.CounterVersion != versionFilter || r.Evidence.Market != market || r.Evidence.Product != product || r.Executed == 0 && state != "executions") {
			continue
		}
		if state != "" && state != "executions" && state != r.State && !(state == "active" && r.Working > 0) {
			continue
		}
		if filter != "" && filter != r.Contract && filter != r.Trader && filter != r.Strategy && filter != r.Request && filter != r.Counter {
			continue
		}
		if state == "executions" {
			history = append(history, e)
			continue
		}
		if count >= (page-1)*orderPageSize && len(items) < orderPageSize {
			items = append(items, r)
		}
		count++
	}
	result := gin.H{"orders": items, "total": count, "page": page, "size": orderPageSize, "snapshot": version}
	if state == "signals" {
		result["observations"] = observations
	} else if state == "executions" {
		fills, total, ok := executionPage(history, page)
		if !ok {
			fail(c, 409, "模拟成交数量或费用不一致，请核对原回执")
			return nil, false
		}
		result["executions"], result["total"] = fills, total
	}
	if s != nil {
		result["at"] = s.at
	}
	return result, true
}

// Capture only the selected versions from the original accepted instruction.
// Report processing and planned replay must never look up today's policies.
type admissionEvidence struct {
	Product        string              `json:"product,omitempty"`
	Market         string              `json:"market,omitempty"`
	LotPolicy      *marketLotReceipt   `json:"lotPolicy,omitempty"`
	MasterScope    *masterScopeReceipt `json:"masterScope,omitempty"`
	At             string              `json:"at"`
	Master         string              `json:"master"`
	Vendor         string              `json:"vendor"`
	CounterVersion string              `json:"counterVersion"`
	Revision       string              `json:"revision"`
	FundVersion    string              `json:"fundVersion"`
	Grant          string              `json:"grant"`
	Receipt        string              `json:"receipt"`
	Margin         string              `json:"margin"`
	Fee            string              `json:"fee"`
	Sources        []admissionSource   `json:"sources"`
}
type admissionSource struct {
	Kind    string `json:"kind"`
	Scope   string `json:"scope"`
	Target  string `json:"target"`
	Batch   string `json:"batch"`
	Version string `json:"version"`
	Start   string `json:"start"`
}

func originalEvidence(q familyOrder, r familyDecision) *admissionEvidence {
	e := &admissionEvidence{Product: r.Quote.Product, Market: r.Quote.Market, LotPolicy: r.LotPolicy, At: q.At, Master: r.Master, Vendor: r.Vendor, CounterVersion: strconv.FormatInt(r.CounterVersion, 10),
		Revision: strconv.FormatInt(r.Revision, 10), FundVersion: strconv.FormatInt(r.FundVersion, 10), Grant: r.Grant, Receipt: r.Receipt, MasterScope: r.MasterScope,
		Margin: r.Quote.Margin.Amount, Fee: r.Quote.Fee.Amount, Sources: make([]admissionSource, 0, 4)}
	for _, src := range []*rateSource{r.Quote.Margin.Floor, r.Quote.Margin.Company, r.Quote.Fee.Floor, r.Quote.Fee.Company} {
		if src != nil {
			rule := src.Rule
			e.Sources = append(e.Sources, admissionSource{Kind: rule.Kind, Scope: rule.Scope, Target: rule.Target, Batch: src.Batch, Version: strconv.Itoa(rule.Version), Start: rule.Start})
		}
	}
	return e
}
