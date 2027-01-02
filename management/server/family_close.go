package main

import (
	"context"
	"errors"
	"math/big"
	"sort"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type closingBook struct {
	first          *dailyStatement // Internal only. Preserve the archived counter snapshot format.
	ExchangeMargin string          `json:"exchangeMargin"`
	Stream         string          `json:"stream"`
	Master         string          `json:"master"`
	Account        string          `json:"account"`
	Market         string          `json:"market"`
	Contract       string          `json:"contract"`
	Currency       string          `json:"currency"`
	Counter        string          `json:"counter"`
	Vendor         string          `json:"vendor"`
	Broker         string          `json:"broker"`
	External       string          `json:"external"`
	Version        string          `json:"version"`
	Source         string          `json:"source"`
	Issue          string          `json:"issue"`
	Bill           *dailyStatement `json:"bill"`
}
type closingTotals struct {
	Master   string      `json:"master"`
	Account  string      `json:"account"`
	Currency string      `json:"currency"`
	Count    int         `json:"count"`
	Bill     moneyFields `json:"bill"`
}
type familyReport struct {
	Day      string           `json:"day"`
	Books    []closingBook    `json:"books"`
	Accounts []*closingTotals `json:"accounts"`
	Masters  []*closingTotals `json:"masters"`
	Counters []*counterClose  `json:"counters"`
}

// Preserve decimal precision, including sums larger than an individual ledger.
func closeAdd(a, b string) string {
	if a == "" {
		return b
	}
	digits := 0
	for _, v := range []string{a, b} {
		if _, tail, ok := strings.Cut(v, "."); ok && len(tail) > digits {
			digits = len(tail)
		}
	}
	return new(big.Rat).Add(rateNumber(a), rateNumber(b)).FloatString(digits)
}
func (t *closingTotals) include(b *dailyStatement) {
	t.Count++
	if b == nil {
		t.Bill = nil
		return
	}
	if t.Bill == nil {
		return
	}
	for k, v := range (moneyFields{"opening": b.Opening, "holdingPnl": b.HoldingPnL, "closePnl": b.ClosePnL, "fee": b.Fee, "exchangeCost": b.ExchangeCost, "balance": b.Balance, "margin": b.Margin, "available": b.Available}) {
		t.Bill[k] = closeAdd(t.Bill[k], v)
	}
}

// A master is a roll-up only. Its own trades, when enabled, occur in the
// input exactly once. Never add the account subtotal to the original rows.
func (r *familyReport) group() error {
	accounts := map[[3]string]*closingTotals{}
	counters := map[string]*counterClose{}
	for _, b := range r.Books {
		if b.Master == "" {
			continue
		}
		for _, id := range []string{b.Account, ""} {
			key := [3]string{b.Master, id, b.Currency}
			t := accounts[key]
			if t == nil {
				t = &closingTotals{Master: b.Master, Account: id, Currency: b.Currency, Bill: moneyFields{}}
				accounts[key] = t
				if id == "" {
					r.Masters = append(r.Masters, t)
				} else {
					r.Accounts = append(r.Accounts, t)
				}
			}
			t.include(b.Bill)
		}
		c := counters[b.Counter]
		if c == nil {
			c = &counterClose{Code: b.Counter, External: b.External, Vendor: b.Vendor, Broker: b.Broker}
			counters[b.Counter] = c
			r.Counters = append(r.Counters, c)
		}
		c.books = append(c.books, b)
	}
	sort.Slice(r.Counters, func(i, j int) bool { return r.Counters[i].Code < r.Counters[j].Code })
	for _, c := range r.Counters {
		if err := c.prepare(r.Day); err != nil {
			return err
		}
	}
	return nil
}

// One read snapshot across every account, currency and correction. No
// market lock, settlement queue or owner RPC is needed for this report.
func (r *familyReport) load(ctx context.Context, tx pgx.Tx, remaining int) error {
	rows, err := tx.Query(ctx, `SELECT p.stream,coalesce(o.master,''),p.account_id,p.market,p.contract,p.currency,
 coalesce(o.counter,''),coalesce(o.vendor,''),coalesce(o.broker,''),coalesce(o.external,'')
 FROM manager_portfolio p LEFT JOIN manager_close_routes o USING(stream)
 WHERE NOT EXISTS(SELECT FROM manager_daily_terms t WHERE t.market=p.stream)
 OR EXISTS(SELECT FROM manager_daily_terms t WHERE t.market=p.stream AND t.day<=$1::date)
 ORDER BY o.master,p.account_id,p.currency,p.market,p.contract LIMIT $2`, r.Day, remaining+1)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var b closingBook
		if err = rows.Scan(&b.Stream, &b.Master, &b.Account, &b.Market, &b.Contract, &b.Currency, &b.Counter, &b.Vendor, &b.Broker, &b.External); err != nil {
			return err
		}
		r.Books = append(r.Books, b)
	}
	if err = rows.Err(); err != nil {
		return err
	}
	if len(r.Books) > remaining {
		return rollIssue{413, "超过单次核验上限 1000 条账簿日，未生成部分汇总"}
	}
	for i := range r.Books {
		b := &r.Books[i]
		if b.Master == "" {
			b.Issue = "登记时无主户及柜台凭据，未纳入汇总"
			continue
		}
		h := ledgerHistory{Stream: b.Stream, Day: r.Day}
		if e := verifiedHistory(ctx, tx, &h); e != nil {
			var issue rollIssue
			if !errors.As(e, &issue) {
				return e
			}
			b.Issue = issue.reason
			continue
		}
		last := h.Items[len(h.Items)-1]
		first := h.Items[0].Bill
		b.first = &first
		b.Source, b.Version, b.Bill = h.Snapshot, last.Version, &last.Bill
		b.ExchangeMargin, err = clearingMargin(h.verified, last.Bill.ClosingLots)
		if err != nil {
			b.Issue = "交易所隔夜保证金依据待核对"
		}
	}
	if err = r.group(); err != nil {
		return err
	}
	for _, c := range r.Counters {
		err = tx.QueryRow(ctx, `SELECT id::text,snapshot,author,reviewer,reason,evidence->>'csv' FROM manager_close_checks checks
 WHERE day=$1::date AND counter=$2 ORDER BY checks.id DESC LIMIT 1`, r.Day, c.Code).Scan(&c.ID, &c.basis, &c.Author, &c.Reviewer, &c.Reason, &c.CSV)
		if errors.Is(err, pgx.ErrNoRows) {
			continue
		}
		if err != nil {
			return err
		}
		if c.basis != c.Snapshot {
			c.Stale = true
			c.Reviewer = ""
			continue
		}
		if err = c.compare(c.CSV); err != nil {
			return err
		}
	}
	return nil
}

type closeAction struct{ Day, Counter, Snapshot, Previous, Action, CSV, Reason string }

func (s scheduleService) familyClose(c *gin.Context) {
	ctx, cancel := context.WithTimeout(c.Request.Context(), 15*time.Second)
	defer cancel()
	in := closeAction{Day: c.Query("day")}
	mode := pgx.ReadOnly
	if c.Request.Method == "POST" {
		mode = pgx.ReadWrite
		if !readBody(c, &in) {
			return
		}
		if !validText(strings.TrimSpace(in.Reason), 200) || in.Snapshot == "" || in.Counter == "" || (in.Action != "submit" && in.Action != "confirm") {
			fail(c, 400, "请核对柜台、操作和原因")
			return
		}
	}
	if !opsDate(in.Day) {
		fail(c, 400, "请指定结算日")
		return
	}
	r := familyReport{Day: in.Day, Books: []closingBook{}, Masters: []*closingTotals{}, Accounts: []*closingTotals{}, Counters: []*counterClose{}}
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: mode}, func(tx pgx.Tx) error {
		if mode == pgx.ReadWrite {
			grant := "settlement.write"
			if in.Action == "confirm" {
				grant = "review"
			}
			if e := checkOperator(ctx, tx, actor(c).Username, grant); e != nil {
				return e
			}
		}
		if e := r.load(ctx, tx, 1000); e != nil {
			return e
		}
		if mode == pgx.ReadOnly {
			return nil
		}
		for _, v := range r.Counters {
			if v.Code == in.Counter {
				return v.record(ctx, tx, in, actor(c).Username)
			}
		}
		return dailyError("未找到对应柜台")
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, r)
}
