package main

import (
	"context"
	"math/big"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// These are verified simulation inputs, not an external market feed. Never
// share a simulated observation across accounts or counter revisions.
type quoteKey struct {
	account, contract, counter string
	version, multiplier        int64
}
type deskQuote struct {
	market, at, price string
	ticks             int64
	signal            simTop
	top               marketTop
}

func (b *traderBook) rememberQuote(q familyOrder, r familyDecision, late bool) {
	k := quoteKey{q.Account, q.Contract, r.Counter, r.CounterVersion, r.Quote.Multiplier}
	if late || q.Top == nil && q.MarketTop == nil {
		if late || r.Executed > 0 {
			delete(b.quotes, k)
		}
		return
	}
	m := deskQuote{market: r.Quote.Market, at: q.At, price: q.Price, ticks: r.ticks}
	if q.MarketTop != nil {
		m.top = *q.MarketTop
	} else {
		m.signal = *q.Top
	}
	if b.quotes == nil {
		b.quotes = make(map[quoteKey]deskQuote)
	}
	b.quotes[k] = m
}

func (m deskQuote) side(short bool, now time.Time) (string, string, string, bool) {
	stamp, price, source := m.top.Exchange, m.top.Bid, "市价单"
	if short {
		price = m.top.Ask
	}
	if m.signal.Sequence != 0 {
		if m.ticks <= 0 || !opsDecimal.MatchString(m.price) {
			return "", "", "", false
		}
		stamp, source = m.signal.Exchange, "策略"
		ticks := m.signal.Bid
		if short {
			ticks = m.signal.Ask
		}
		value := new(big.Rat).Mul(rateNumber(m.price), big.NewRat(ticks, m.ticks))
		price = value.FloatString(9)
		if value.Cmp(rateNumber(price)) != 0 {
			return "", "", "", false
		}
	}
	if now.IsZero() || simTime(stamp) <= 0 || simTime(stamp) > simTime(m.at) || simTime(m.at) > now.UnixNano() || now.UnixNano()-simTime(stamp) > int64(time.Second) || price == "" {
		return "", "", "", false
	}
	return price, stamp, source, true
}

// Use exact remaining notional (including any applied settlement), never
// the display-rounded weighted average. Missing coverage suppresses the sum.
func (p fundPicture) floating(id string, rows []positionPicture) (int64, bool) {
	complete := true
	total := new(big.Int)
	for i := range rows {
		r := &rows[i]
		version, e1 := strconv.ParseInt(r.Version, 10, 64)
		mult, e2 := strconv.ParseInt(r.Multiplier, 10, 64)
		m, ok := p.quotes[quoteKey{id, r.Contract, r.Counter, version, mult}]
		price, stamp, source, fresh := m.side(r.Side == "short", p.clock)
		nominal, valid := new(big.Rat).SetString(r.Notional)
		if !ok || !fresh || !valid || e1 != nil || e2 != nil || mult <= 0 || r.Lots <= 0 {
			complete = false
			continue
		}
		mark, ok := new(big.Rat).SetString(price)
		if !ok || mark.Sign() <= 0 {
			complete = false
			continue
		}
		mark.Mul(mark, big.NewRat(mult, 1)).Mul(mark, big.NewRat(int64(r.Lots), 1))
		delta := mark.Sub(mark, nominal)
		if r.Side == "short" {
			delta.Neg(delta)
		}
		delta.Mul(delta, scaleMinor(p.digits))
		if !delta.IsInt() || !delta.Num().IsInt64() {
			complete = false
			continue
		}
		r.MarkPrice, r.MarkTime, r.MarkSource = price, stamp, source
		r.Floating = minorDisplay(delta.Num().Int64(), p.digits)
		total.Add(total, delta.Num())
	}
	return total.Int64(), complete && total.IsInt64()
}

// Query only from the same read transaction after the caller has matched
// every opening balance and ledger watermark against the owner snapshot.
func (p fundPicture) valueAccounts(ctx context.Context, tx pgx.Tx, members []gin.H) error {
	wanted := map[string]gin.H{}
	ids := make([]string, 0, len(members))
	for _, r := range members {
		id := r["account"].(string)
		if r["remaining"] == nil || r["floating"] == nil {
			continue
		}
		wanted[id] = r
		ids = append(ids, id)
	}
	if len(ids) == 0 {
		return nil
	}
	lines, err := p.marketLines(ctx, tx, wanted)
	if err != nil {
		return err
	}
	rows, err := tx.Query(ctx, `SELECT account_id,equity::text,margin::text FROM manager_fund_balances
 WHERE account_id=ANY($1::text[]) AND currency=$2 AND day=$3::date`, ids, p.currency, tradeDay)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var id, equity, margin string
		if err := rows.Scan(&id, &equity, &margin); err != nil {
			return err
		}
		r := wanted[id]
		base, e1 := minorValue(equity, p.digits)
		used, e2 := minorValue(margin, p.digits)
		move, e3 := minorValue(r["floating"].(string), p.digits)
		net, ok := p.confirmedNet(id)
		value, okValue := checkedCash(base, net, move)
		occupied, okMargin := checkedCash(used, p.usage[id].margin)
		if e1 != nil || e2 != nil || e3 != nil || !ok || !okValue || !okMargin || used < 0 || occupied < 0 {
			r["valuationWarning"] = "权益或保证金暂不可核对"
			continue
		}
		r["dynamicEquity"] = minorDisplay(value, p.digits)
		if value <= 0 {
			r["equityNonPositive"] = true
			r["valuationWarning"] = "动态权益非正，风险度不可用"
			continue
		}
		ratio := big.NewRat(occupied, value)
		percent := new(big.Rat).Mul(ratio, big.NewRat(100, 1))
		r["riskPercent"] = percent.FloatString(4)
		applyRiskLines(r, lines[id], percent)
		if occupied >= value {
			r["marginReached"] = true
			r["valuationWarning"] = "持仓保证金达到或超过动态权益"
		}
	}
	return rows.Err()
}
