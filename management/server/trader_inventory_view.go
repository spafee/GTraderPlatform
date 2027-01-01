package main

import (
	"cmp"
	"math/big"
	"slices"
	"strconv"
	"strings"
)

// Only copy verified quantities on the desk path. Aggregate, sort and price on
// the reader, so a slow account query never owns the admission mutex.
type positionFact struct {
	key               inventoryKey
	token             string
	executed, working int
	closing           bool
}
type positionPicture struct {
	Floating      string `json:"floating,omitempty"`
	MarkPrice     string `json:"markPrice,omitempty"`
	MarkTime      string `json:"markTime,omitempty"`
	MarkSource    string `json:"markSource,omitempty"`
	Contract      string `json:"contract"`
	Counter       string `json:"counter"`
	Version       string `json:"counterVersion"`
	Multiplier    string `json:"multiplier"`
	Purpose       string `json:"purpose"`
	Side          string `json:"side"`
	Lots          int    `json:"lots"`
	OvernightLots int    `json:"overnightLots"`
	Locked        int    `json:"locked"`
	Free          int    `json:"free"`
	Notional      string `json:"notional"`
	Average       string `json:"average"`
	Margin        string `json:"margin"`
}
type positionSum struct {
	lots, locked, expected, overnight int
	margin, notional                  big.Int
}

func (p fundPicture) positions(id string, margin int64) ([]positionPicture, bool) {
	sums := make(map[inventoryKey]*positionSum)
	entry := func(k inventoryKey) *positionSum {
		if sums[k] == nil {
			sums[k] = &positionSum{}
		}
		return sums[k]
	}
	// Reconcile gross exposure and outstanding close reservations independently
	// from the current FIFO parcels. A matching net position alone is insufficient.
	claims := make(map[string]positionFact)
	for _, f := range p.facts {
		if f.key.account != id {
			continue
		}
		g := entry(f.key)
		if f.closing {
			g.expected -= f.executed
			if f.working > 0 {
				if _, duplicate := claims[f.token]; duplicate || f.token == "" {
					return nil, false
				}
				claims[f.token] = f
			}
		} else {
			g.expected += f.executed
		}
	}
	var total big.Int
	for _, lot := range p.inventory {
		k := lot.key
		if k.account != id || lot.lots == 0 {
			continue
		}
		if lot.lots < 0 || k.multiplier <= 0 || lot.value <= 0 || lot.margin < 0 {
			return nil, false
		}
		g := entry(k)
		g.lots += lot.lots
		if lot.overnight {
			g.overnight += lot.lots
		}
		if lot.token != "" {
			f, ok := claims[lot.token]
			if !ok || f.key != k || f.working < lot.lots {
				return nil, false
			}
			f.working -= lot.lots
			claims[lot.token] = f
			g.locked += lot.lots
		}
		g.notional.Add(&g.notional, new(big.Int).Mul(big.NewInt(lot.value), big.NewInt(int64(lot.lots))))
		g.margin.Add(&g.margin, big.NewInt(lot.margin))
		total.Add(&total, big.NewInt(lot.margin))
	}
	if total.Cmp(big.NewInt(margin)) != 0 {
		return nil, false
	}
	for _, f := range claims {
		if f.working != 0 {
			return nil, false
		}
	}
	out := make([]positionPicture, 0, len(sums))
	for k, g := range sums {
		if g.lots != g.expected {
			return nil, false
		}
		if g.lots == 0 {
			continue
		}
		side := "long"
		if k.short {
			side = "short"
		}
		nominal := new(big.Rat).Quo(new(big.Rat).SetInt(&g.notional), scaleMinor(p.digits))
		units := new(big.Int).Mul(big.NewInt(k.multiplier), big.NewInt(int64(g.lots)))
		price := new(big.Rat).Quo(nominal, new(big.Rat).SetInt(units))
		avg := strings.TrimRight(strings.TrimRight(price.FloatString(8), "0"), ".")
		out = append(out, positionPicture{Contract: k.contract, Counter: k.counter, Version: strconv.FormatInt(k.version, 10),
			Multiplier: strconv.FormatInt(k.multiplier, 10), Purpose: k.purpose, Side: side, Lots: g.lots, OvernightLots: g.overnight, Locked: g.locked, Free: g.lots - g.locked, Notional: nominal.FloatString(p.digits), Average: avg, Margin: minorDisplay(g.margin.Int64(), p.digits)})
	}
	slices.SortFunc(out, func(a, b positionPicture) int {
		return cmp.Or(cmp.Compare(a.Contract, b.Contract), cmp.Compare(a.Counter, b.Counter), cmp.Compare(a.Version, b.Version), cmp.Compare(a.Purpose, b.Purpose), cmp.Compare(a.Side, b.Side), cmp.Compare(a.Multiplier, b.Multiplier))
	})
	return out, true
}
