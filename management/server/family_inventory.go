package main

import (
	"math/big"
	"strconv"
)

// Independently reconstruct the owner's FIFO claims from the immutable orders.
// Matching uses the original counter version, never a new route's position.
type inventoryKey struct {
	account, contract, counter, purpose string
	version, multiplier                 int64
	short                               bool
}
type fillParcel struct {
	market        string
	cutRow        int
	key           inventoryKey
	token         string
	lots          int
	value, margin int64
	overnight     bool
}
type dayInventory []fillParcel

func (q familyOrder) closing() bool { return q.Offset == "closeToday" || q.Offset == "close" }
func (q familyOrder) inventoryKey(r familyDecision) inventoryKey {
	return inventoryKey{q.Account, q.Contract, r.Counter, q.Purpose, r.CounterVersion, r.Quote.Multiplier, (q.Direction == "sell") != q.closing()}
}

func (q familyOrder) unitValue(r familyDecision) int64 {
	if q.Lots <= 0 || q.Price == "" || r.Quote.Multiplier <= 0 {
		return 0
	}
	unit := rateNotional(q.Price, 1, r.Quote.Multiplier)
	unit.Mul(unit, scaleMinor(r.Quote.Digits))
	if !unit.IsInt() || !unit.Num().IsInt64() || unit.Sign() <= 0 || unit.Num().Int64() > ((1<<63)-1)/int64(q.Lots) {
		return 0
	}
	return unit.Num().Int64()
}

func (p *fillParcel) take(n int) fillParcel {
	part := *p
	part.lots = n
	m := new(big.Int).Mul(big.NewInt(p.margin), big.NewInt(int64(n)))
	part.margin = m.Quo(m, big.NewInt(int64(p.lots))).Int64()
	p.margin -= part.margin
	p.lots -= n
	return part
}

func (lots *dayInventory) reserve(key inventoryKey, n int, token string) bool {
	next := make(dayInventory, 0, len(*lots)+1)
	for _, p := range *lots {
		if n > 0 && p.token == "" && p.key == key && p.lots > 0 {
			part := p.take(min(n, p.lots))
			part.token = token
			next = append(next, part)
			n -= part.lots
		}
		if p.lots > 0 {
			next = append(next, p)
		}
	}
	if n != 0 {
		return false
	}
	*lots = next
	return true
}

// A replay has no delta. Only an acknowledged cancellation releases a claim.
func (lots *dayInventory) settle(q familyOrder, r *familyDecision, previous int, oldMargin int64, cancel bool) (int64, int64, error) {
	n := r.Executed - previous
	if !q.closing() {
		if n > 0 {
			*lots = append(*lots, fillParcel{market: r.Quote.Market, overnight: q.Overnight, key: q.inventoryKey(*r), lots: n, value: q.unitValue(*r), margin: r.filledMargin - oldMargin})
		}
		return 0, 0, nil
	}
	var margin, pnl big.Int
	value := q.unitValue(*r)
	for i := range *lots {
		p := &(*lots)[i]
		if p.token != r.Token {
			continue
		}
		if n > 0 && p.lots > 0 {
			part := p.take(min(n, p.lots))
			n -= part.lots
			gain := value - p.value
			if p.key.short {
				gain = -gain
			}
			margin.Add(&margin, big.NewInt(part.margin))
			pnl.Add(&pnl, new(big.Int).Mul(big.NewInt(gain), big.NewInt(int64(part.lots))))
		}
		if cancel {
			p.token = ""
		}
	}
	if n != 0 || !margin.IsInt64() || !pnl.IsInt64() {
		return 0, 0, errFamilyReceipt
	}
	released, gain := margin.Int64(), pnl.Int64()
	var ok bool
	if r.released, ok = checkedCash(r.released, released); !ok {
		return 0, 0, errFamilyReceipt
	}
	if r.realized, ok = checkedCash(r.realized, gain); !ok {
		return 0, 0, errFamilyReceipt
	}
	r.Released = minorDisplay(r.released, r.Quote.Digits)
	r.Realized = minorDisplay(r.realized, r.Quote.Digits)
	return released, gain, nil
}

func checkedCash(base int64, changes ...int64) (int64, bool) {
	sum := big.NewInt(base)
	for _, v := range changes {
		sum.Add(sum, big.NewInt(v))
	}
	return sum.Int64(), sum.IsInt64()
}

func (v *familyCheck) claim(q familyOrder, r *familyDecision, seq int64) bool {
	return !q.closing() || v.inventory.reserve(q.inventoryKey(*r), q.Lots, strconv.FormatInt(seq, 10))
}
