package main

import (
	"errors"
	"maps"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// Include settlement-only changes, which need not append an order.
func (d *traderDesk) pictureID(s *deskPicture) string {
	if s == nil {
		return ""
	}
	return d.epoch + "." + strconv.FormatInt(s.at.UnixNano(), 10)
}

type monitorBucket struct {
	Account  string `json:"account"`
	Trader   string `json:"trader"`
	Contract string `json:"contract"`
	Currency string `json:"currency"`
	Orders   int    `json:"orders"`
	Working  int    `json:"working"`
	Pending  int    `json:"pending"`
	Rejected int    `json:"rejected"`
	Executed int    `json:"executed"`
}

// Only expose the simulated owner's confirmed cuts. No ledger sources,
// private receipt bodies, or management scheduler state enter this view.
type monitorSettlement struct {
	Market          string `json:"market"`
	Day             string `json:"day"`
	CalendarVersion string `json:"calendarVersion"`
	OwnerCut        string `json:"ownerCut"`
	Revision        string `json:"revision"`
}

func settlementPicture(b *traderBook) []monitorSettlement {
	if b.frozen || b.stopped() || len(b.closings) == 0 {
		return nil
	}
	rows := make([]monitorSettlement, 0, len(b.closings))
	for market, cut := range b.closings {
		q := cut.boundary
		if market != q.Market || cut.digest == "" || (cut.revision > 0 && (cut.receipt == "" || cut.applied == "")) {
			continue
		}
		rows = append(rows, monitorSettlement{Market: market, Day: q.Day, CalendarVersion: strconv.FormatUint(q.CalendarVersion, 10), OwnerCut: strconv.FormatUint(q.OwnerCut, 10), Revision: strconv.FormatUint(cut.revision, 10)})
	}
	return rows
}

type monitorFamily struct {
	Performance []deskPerformance   `json:"performance"`
	Settlements []monitorSettlement `json:"settlements"`
	Master      string              `json:"master"`
	Currency    string              `json:"currency"`
	Pin         string              `json:"pin"`
	At          time.Time           `json:"at"`
	Basis       string              `json:"basis"`
	Remaining   string              `json:"remaining"`
	Members     []gin.H             `json:"members"`
	Buckets     []monitorBucket     `json:"buckets"`
}

// Only query the immutable projection. Count the latest state once per
// request line, never double-counting partial fills or pending cancels.
func (s *deskPicture) familyBuckets(bases bookBases, currency string) []monitorBucket {
	out := []monitorBucket{}
	index := map[[4]string]int{}
	s.visitFamily(bases, currency, func(e *orderChange) {
		r := e.item
		group := [4]string{e.account, r.Trader, r.Contract, r.Currency}
		i, ok := index[group]
		if !ok {
			i = len(out)
			index[group] = i
			out = append(out, monitorBucket{Account: e.account, Trader: r.Trader, Contract: r.Contract, Currency: r.Currency})
		}
		b := &out[i]
		b.Orders++
		b.Working += r.Working
		b.Executed += r.Executed
		if r.State == "pending" {
			b.Pending++
		}
		if r.State == "rejected" {
			b.Rejected++
		}
	})
	return out
}
func (s *deskPicture) visitFamily(bases bookBases, currency string, visit func(*orderChange)) {
	type key struct {
		account, trader, request string
		line                     int
	}
	seen := map[key]bool{}

	for e := s.latest; e != nil; e = e.previous {
		if _, ok := bases[e.account]; !ok || e.signal != nil {
			continue
		}
		r := e.item
		k := key{e.account, r.Trader, r.Request, r.Row}
		if seen[k] {
			continue
		}
		seen[k] = true
		// An early rejection may have no currency. Keep it separate from
		// priced orders and do not assign it to the selected currency.
		if r.Currency != currency && r.Currency != "" {
			continue
		}
		visit(e)
	}
}

func (d *traderDesk) familyMonitor(c *gin.Context, s *deskPicture, master string) {
	currency := c.Query("currency")
	if !actor(c).Can("risk.read") {
		fail(c, 403, "需要风险查询权限")
		return
	}
	if !opsCurrency.MatchString(currency) {
		fail(c, 400, "请选择币种")
		return
	}
	out := monitorFamily{Master: master, Currency: currency, Settlements: []monitorSettlement{}, Members: []gin.H{}, Buckets: []monitorBucket{}}
	if s != nil {
		for _, p := range s.funds {
			if p.master != master || p.currency != currency {
				continue
			}
			out.At, out.Pin = p.at, d.pictureID(s)
			out.Buckets = s.familyBuckets(p.bases, currency)
			if actor(c).Can("report.read") {
				out.Performance = s.performance(p.bases, currency, p.digits)
			}
			for _, id := range slices.Sorted(maps.Keys(p.bases)) {
				row := p.row(id)
				row["account"] = id
				delete(row, "positions")
				delete(row, "quantities")
				delete(row, "family")
				out.Members = append(out.Members, row)
			}
			if p.frozen {
				out.Basis = "核心已冻结，保留最近一次委托记录"
				break
			}
			select {
			case <-p.done:
				out.Basis = "模拟核心已停止，保留最近一次委托记录"
			default:
			}
			if out.Basis != "" {
				break
			}
			out.Settlements = append(out.Settlements, p.settlements...)
			slices.SortFunc(out.Settlements, func(a, b monitorSettlement) int { return strings.Compare(a.Market, b.Market) })
			if len(p.remaining) == 0 {
				out.Basis = "暂无主子合计额度回执"
				break
			}
			out.Remaining = minorDisplay(p.family, p.digits)
			ctx := c.Request.Context()
			err := pgx.BeginTxFunc(ctx, d.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
				digits, _, err := currencyRule(ctx, tx, currency)
				if errors.Is(err, errCurrencyRule) || err == nil && digits != p.digits {
					out.Basis = "币种精度待核对"
					return nil
				}
				if err != nil {
					return err
				}
				if err := p.showLoss(ctx, tx, out.Members); err != nil {
					return err
				}
				bases, err := readBookBases(ctx, tx, master, currency, digits)
				var conflict bookConflict
				if errors.As(err, &conflict) {
					out.Basis = conflict.Error()
					return nil
				}
				if err != nil {
					return err
				}
				if !maps.Equal(bases, p.bases) {
					out.Basis = "主子资金或成员已变化，以下为原模拟账簿"
					return nil
				}
				return p.valueAccounts(ctx, tx, out.Members)
			})
			if err != nil {
				internal(c, err)
				return
			}
			break
		}
	}
	c.JSON(200, out)
}
