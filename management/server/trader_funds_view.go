package main

import (
	"errors"
	"maps"
	"slices"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type bookUsage struct {
	margin, fee, held, realized, marked int64
	invalid                             bool
	pending                             int
}
type fundPicture struct {
	settlements      []monitorSettlement
	clock            time.Time
	quotes           map[quoteKey]deskQuote
	quantitiesByKey  map[[2]string]quantityUsage
	inventory        dayInventory
	facts            []positionFact
	currency, master string
	digits           int
	bases            bookBases
	remaining        map[string]int64
	family           int64
	usage            map[string]bookUsage
	done             <-chan struct{}
	frozen           bool
	at               time.Time
}

// Only the desk owner publishes. Readers never compete for admission or
// hold up cancellation while fetching the independent management snapshot.
func (d *traderDesk) publishFunds() {
	pictures := make([]fundPicture, 0, len(d.books))
	indices := map[*traderBook]int{}
	now := time.Now().UTC()
	for k, b := range d.books {
		usage := map[string]bookUsage{}
		for account, delta := range b.marks {
			usage[account] = bookUsage{margin: delta.margin, marked: delta.pnl}
		}
		indices[b] = len(pictures)
		pictures = append(pictures, fundPicture{settlements: settlementPicture(b), quotes: maps.Clone(b.quotes), clock: b.latest, quantitiesByKey: maps.Clone(b.check.usage), inventory: slices.Clone(b.check.inventory), currency: k[1], master: b.master, digits: b.digits, bases: maps.Clone(b.opening), remaining: maps.Clone(b.check.remaining), family: b.check.family, usage: usage, done: b.done, frozen: b.frozen, at: now})
	}
	for _, o := range d.orders {
		r := &o.decision
		pic := &pictures[indices[o.book]]
		pic.facts = append(pic.facts, positionFact{key: o.order.inventoryKey(*r), token: r.Token, executed: r.Executed, working: r.Working, closing: o.order.closing()})
		u := pic.usage[r.Account]
		add := func(dst *int64, delta int64) {
			var ok bool
			*dst, ok = checkedCash(*dst, delta)
			u.invalid = u.invalid || !ok
		}
		add(&u.margin, r.filledMargin-r.released)
		add(&u.fee, r.filledFee)
		add(&u.realized, r.realized)
		if r.Working > 0 {
			add(&u.held, (r.margin-r.filledMargin)+(r.fee-r.filledFee))
		}
		if o.pending {
			u.pending++
		}
		pic.usage[r.Account] = u
	}
	slices.SortFunc(pictures, func(a, b fundPicture) int { return strings.Compare(a.currency, b.currency) })
	d.published.Store(&deskPicture{pictures, d.latest, now})
}

func (p fundPicture) row(id string) gin.H {
	base := p.bases[id]
	money := func(n int64) string { return minorDisplay(n, p.digits) }
	r := gin.H{"master": p.master, "currency": p.currency, "at": p.at, "base": money(base.cash)}
	select {
	case <-p.done:
		if !p.frozen {
			r["warning"] = "模拟核心已停止，保留原占用，请核对交接记录"
			return r
		}
	default:
	}
	if p.frozen {
		r["warning"] = "核心已冻结，结果未决"
		return r
	}
	r["family"] = money(p.family)
	left, ok := p.remaining[id]
	if !ok {
		r["warning"] = "本户暂无核心额度回执"
		return r
	}
	u := p.usage[id]
	expected, valid := checkedCash(max(0, base.cash), u.realized, u.marked, -u.held, -u.margin, -u.fee)
	if u.invalid || u.margin < 0 || !valid || expected != left {
		r["warning"] = "回执金额不一致，需核查"
		return r
	}
	if positions, verified := p.positions(id, u.margin); verified {
		if !p.clock.IsZero() {
			r["valuationAt"] = p.clock
		}
		if move, complete := p.floating(id, positions); complete {
			r["floating"] = money(move)
		} else {
			r["valuationWarning"] = "部分持仓缺同账户、同柜台版本的有效模拟盘口"
		}
		r["positions"] = positions
		if q, ok := p.quantities(id, positions); ok {
			r["quantities"] = q
		} else {
			r["quantityWarning"] = "开仓成交、挂单或持仓与数量占用不一致"
		}
	} else {
		r["positionWarning"] = "今仓数量、占用或保证金与委托回执不一致"
	}
	r["realized"] = money(u.realized)
	r["marked"] = money(u.marked)
	if left < 0 || p.family < 0 {
		r["cashShort"] = true
		r["warning"] = "平仓后可用资金不足，请核查"
	}
	r["remaining"], r["held"], r["margin"], r["fee"], r["pending"] = money(left), money(u.held), money(u.margin), money(u.fee), u.pending
	return r
}

func (d *traderDesk) tradingBook(c *gin.Context) {
	id := c.Query("account")
	if !idPattern.MatchString(id) || c.Query("day") != tradeDay {
		fail(c, 400, "请选择交易账户及当前交易日")
		return
	}
	ctx := c.Request.Context()
	rows := []gin.H{}
	snap := d.published.Load()
	if snap == nil {
		var other bool
		if err := d.db.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_trader_desks WHERE day=$1::date AND epoch<>$2)", tradeDay, d.epoch).Scan(&other); err != nil {
			internal(c, err)
			return
		}
		if other {
			fail(c, 409, "该交易日已绑定其他模拟账簿，请核对原实例")
			return
		}
	}
	c.Header("Cache-Control", "no-store")
	if c.Query("view") == "family" {
		d.familyMonitor(c, snap, id)
		return
	}
	if snap != nil && len(snap.funds) > 0 {
		err := pgx.BeginTxFunc(ctx, d.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
			for _, p := range snap.funds {
				if _, ok := p.bases[id]; !ok {
					continue
				}
				r := p.row(id)
				r["account"] = id
				rows = append(rows, r)
				if q, ok := r["quantities"].([]contractUsage); ok && len(q) > 0 {
					grant, err := currentMandate(ctx, tx, id, tradeDay)
					if err != nil {
						return err
					}
					var revision grantVersions
					err = tx.QueryRow(ctx, "SELECT version,"+grantFloorSQL+" FROM manager_accounts WHERE id=$1", id).Scan(&revision.current, &revision.floor)
					if err != nil && !errors.Is(err, pgx.ErrNoRows) {
						return err
					}
					if err == nil && compareLimits(q, grant, revision) {
						r["currentCaps"] = grant.Policy.quantityLimits
						r["currentGrant"] = grant.ID
					} else {
						r["quantityWarning"] = "当前授权、接收回执或账户版本待核对，仅显示快照用量"
					}
				}
				digits, _, err := currencyRule(ctx, tx, p.currency)
				if errors.Is(err, errCurrencyRule) || err == nil && digits != p.digits {
					r["basis"] = "币种精度待核对"
					continue
				}
				if err != nil {
					return err
				}
				bases, err := readBookBases(ctx, tx, p.master, p.currency, digits)
				var conflict bookConflict
				if errors.As(err, &conflict) {
					r["basis"] = conflict.Error()
					continue
				}
				if err != nil {
					return err
				}
				if current, ok := bases[id]; ok {
					r["managed"] = minorDisplay(current.cash, digits)
				}
				if !maps.Equal(bases, p.bases) {
					r["basis"] = "主子资金或成员已变化，待核对"
				} else {
					r["basis"] = "主子资金版本一致"
					if err := p.valueAccounts(ctx, tx, []gin.H{r}); err != nil {
						return err
					}
				}
			}
			return nil
		})
		if err != nil {
			internal(c, err)
			return
		}
	}
	out, ok := d.monitorOrders(c, snap, id)
	if !ok {
		return
	}
	out["account"], out["day"], out["offline"], out["rows"] = id, tradeDay, true, rows
	c.JSON(200, out)
}

func traderBusinessDay(c *gin.Context) {
	if mode, _ := profile(); mode == "runtime" && (actor(c).RunAccount || runtimeDay == "") {
		fail(c, 403, "当前交易日不可核账")
	}
}
