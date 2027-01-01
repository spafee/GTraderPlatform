package main

import (
	"context"
	"errors"
	"slices"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type periodLine struct {
	Day      string      `json:"day"`
	Stream   string      `json:"stream"`
	Master   string      `json:"master"`
	Account  string      `json:"account"`
	Market   string      `json:"market"`
	Contract string      `json:"contract"`
	Counter  string      `json:"counter"`
	Version  string      `json:"version"`
	Issue    string      `json:"issue"`
	Amounts  moneyFields `json:"amounts"`
}
type periodGroup struct {
	Target      string       `json:"target"`
	Currency    string       `json:"currency"`
	Corrections int          `json:"corrections"`
	Corrected   int          `json:"corrected"`
	Missing     int          `json:"missing"`
	Amounts     moneyFields  `json:"amounts"`
	Lines       []periodLine `json:"lines"`
}
type periodCheck struct {
	Day         string `json:"day"`
	Counter     string `json:"counter"`
	Status      string `json:"status"`
	Differences *int   `json:"differences"`
}
type periodReport struct {
	Revision string         `json:"revision"`
	From     string         `json:"from"`
	To       string         `json:"to"`
	Group    string         `json:"group"`
	Days     int            `json:"days"`
	Groups   []*periodGroup `json:"groups"`
	Checks   []periodCheck  `json:"checks"`
}

// Sum changes only. Neither the daily ending balance nor a carried margin is a flow.
func periodNet(b *dailyStatement) string {
	return closeAdd(closeAdd(b.HoldingPnL, b.ClosePnL), negateAmount(b.Fee))
}
func (g *periodGroup) add(day string, b closingBook) {
	l := periodLine{Day: day, Stream: b.Stream, Master: b.Master, Account: b.Account, Market: b.Market, Contract: b.Contract, Counter: b.Counter, Version: b.Version, Issue: b.Issue}
	last := b.Bill
	v, err := strconv.Atoi(b.Version)
	if last == nil || b.first == nil || err != nil || v < 1 {
		g.Missing++
		g.Amounts = nil
		if l.Issue == "" {
			l.Issue = "缺少核验版本"
		}
	} else {
		if v > 1 {
			g.Corrected++
			g.Corrections += v - 1
		}
		net := periodNet(last)
		l.Amounts = moneyFields{"holdingPnl": last.HoldingPnL, "closePnl": last.ClosePnL, "fee": last.Fee, "cost": last.ExchangeCost, "income": last.CompanyIncome, "net": net, "change": closeAdd(net, negateAmount(periodNet(b.first)))}
		if g.Amounts != nil {
			for k, v := range l.Amounts {
				g.Amounts[k] = closeAdd(g.Amounts[k], v)
			}
		}
	}
	g.Lines = append(g.Lines, l)
}

// A shared counter is checked once per day, across all its currencies and accounts.
func (r *periodReport) include(day familyReport, index map[[2]string]*periodGroup) {
	r.Days++
	for _, b := range day.Books {
		target := b.Master
		switch r.Group {
		case "account":
			target = b.Account
		case "counter":
			target = b.Counter
		case "market":
			target = b.Market
		case "contract":
			target = b.Contract
		}
		key := [2]string{target, b.Currency}
		g := index[key]
		if g == nil {
			g = &periodGroup{Target: target, Currency: b.Currency, Amounts: moneyFields{}}
			index[key] = g
			r.Groups = append(r.Groups, g)
		}
		g.add(day.Day, b)
	}
	for _, c := range day.Counters {
		check := periodCheck{Day: day.Day, Counter: c.Code}
		switch {
		case c.Issue != "":
			check.Status = c.Issue
		case c.Stale:
			check.Status = "结算已变化，需重核"
		case c.ID == "":
			check.Status = "待录入"
		default:
			n := len(c.Differences)
			check.Differences = &n
			switch {
			case n > 0:
				check.Status = "存在差异"
			case c.Reviewer == "":
				check.Status = "待复核"
			default:
				check.Status = "已复核"
			}
		}
		r.Checks = append(r.Checks, check)
	}
}

// Bound CPU-heavy historical replay separately from the regular single-day view.
var periodSlot = make(chan struct{}, 1)

func (s scheduleService) familyPeriod(c *gin.Context) {
	r := periodReport{From: c.Query("from"), To: c.Query("to"), Group: c.Query("group"), Groups: []*periodGroup{}, Checks: []periodCheck{}}
	if r.invalid() {
		fail(c, 400, "请核对分组和起止日，最多 366 个自然日")
		return
	}
	select {
	case periodSlot <- struct{}{}:
		defer func() { <-periodSlot }()
	default:
		fail(c, 429, "已有跨日核验进行中，请稍后再试")
		return
	}
	ctx, cancel := context.WithTimeout(c.Request.Context(), 15*time.Second)
	defer cancel()
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		return r.load(ctx, tx)
	})
	if errors.Is(ctx.Err(), context.DeadlineExceeded) {
		fail(c, 504, "核验超时，请缩短日期范围")
		return
	}
	if err != nil {
		rollFail(c, err)
		return
	}
	c.Header("Cache-Control", "no-store")
	c.JSON(200, r)
}

func (r periodReport) invalid() bool {
	start, _ := time.Parse(time.DateOnly, r.From)
	end, _ := time.Parse(time.DateOnly, r.To)
	return !opsDate(r.From) || !opsDate(r.To) || end.Before(start) || end.Sub(start) > 365*24*time.Hour || !slices.Contains([]string{"master", "account", "counter", "market", "contract"}, r.Group)
}
func (r *periodReport) load(ctx context.Context, tx pgx.Tx) error {
	// Use the same eligible membership and original route as the daily statement.
	// Enumerate terms, including those without a publication, never just successful closings.
	rows, e := tx.Query(ctx, `SELECT DISTINCT to_char(t.day,'YYYY-MM-DD') AS day
 FROM manager_daily_terms t JOIN manager_portfolio p ON p.stream=t.market
 WHERE t.day BETWEEN $1::date AND $2::date ORDER BY day`, r.From, r.To)
	if e != nil {
		return e
	}
	days, e := pgx.CollectRows(rows, pgx.RowTo[string])
	if e != nil {
		return e
	}
	index := map[[2]string]*periodGroup{}
	count := 0
	for _, day := range days {
		daily := familyReport{Day: day}
		if e = daily.load(ctx, tx, 1000-count); e != nil {
			return e
		}
		count += len(daily.Books)
		r.include(daily, index)
	}
	r.Revision, e = fundDigest("family-period-v1", *r)
	return e
}
