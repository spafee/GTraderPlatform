package main

import (
	"math/big"
	"time"
)

// marketTop is a single-use, simulated level one observation. Prices are
// decimal strings. No supplied fill or remainder can override the observation.
type marketTop struct {
	Sequence int    `json:"sequence"`
	Exchange string `json:"exchange"`
	Received string `json:"received"`
	Bid      string `json:"bid"`
	Ask      string `json:"ask"`
	BidLots  int    `json:"bidLots"`
	AskLots  int    `json:"askLots"`
}

func (q *familyOrder) resolveMarketOrder() bool {
	m := q.MarketTop
	if q.OrderType != "market" {
		return m == nil
	}
	if m == nil || q.Top != nil || q.Price != "" || q.Filled != 0 || q.Cancel || m.Sequence < 1 || m.Sequence > 999999999 ||
		m.BidLots < 1 || m.AskLots < 1 || m.BidLots > 999999999 || m.AskLots > 999999999 ||
		!opsDecimal.MatchString(m.Bid) || !opsDecimal.MatchString(m.Ask) || rateNumber(m.Bid).Sign() <= 0 || rateNumber(m.Bid).Cmp(rateNumber(m.Ask)) >= 0 {
		return false
	}
	x, y, z := simTime(m.Exchange), simTime(m.Received), simTime(q.At)
	if x <= 0 || x > y || y > z || z-x > int64(time.Second) {
		return false
	}
	q.Price, q.Filled = m.Ask, min(q.Lots, m.AskLots)
	if q.Direction == "sell" {
		q.Price, q.Filled = m.Bid, min(q.Lots, m.BidLots)
	}
	q.Cancel = q.Filled < q.Lots
	return true
}

func (m marketTop) aligned(step *big.Rat) bool {
	for _, price := range []string{m.Bid, m.Ask} {
		ticks := new(big.Rat).Quo(rateNumber(price), step)
		if !ticks.IsInt() || !ticks.Num().IsInt64() {
			return false
		}
	}
	return true
}

type marketPoint struct {
	sequence int
	exchange int64
}
type marketHistory map[string]marketPoint

// Consume the observation even on a risk denial after it reaches the owner.
// Stage the update until bind, so a preparation error never advances the book.
func (h marketHistory) advance(q familyOrder) bool {
	m := q.MarketTop
	if m == nil {
		return true
	}
	prev := h[q.Contract]
	x := simTime(m.Exchange)
	if m.Sequence <= prev.sequence || x < prev.exchange {
		return false
	}
	h[q.Contract] = marketPoint{m.Sequence, x}
	return true
}

// Recompute derived fields before rebuilding the original request digest.
func (q familyOrder) validMarketReplay() bool {
	if q.OrderType != "market" {
		return q.MarketTop == nil
	}
	raw := q
	raw.Price, raw.Filled, raw.Cancel = "", 0, false
	return raw.resolveMarketOrder() && raw.Price == q.Price && raw.Filled == q.Filled && raw.Cancel == q.Cancel
}
