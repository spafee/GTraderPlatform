package main

import (
	"fmt"
	"math/big"
	"regexp"
	"strings"
	"time"
)

// Only a simulation observation. Neither a feed credential nor an order grant.
type simTop struct {
	Sequence int    `json:"sequence"`
	Exchange string `json:"exchange"`
	Received string `json:"received"`
	Bid      int64  `json:"bidTicks"`
	Ask      int64  `json:"askTicks"`
	BidLots  int    `json:"bidLots"`
	AskLots  int    `json:"askLots"`
}

func simTime(s string) int64 {
	t, err := time.Parse(time.RFC3339Nano, s)
	if err != nil || t.Year() < 1971 || t.Year() > 2261 {
		return 0
	}
	return t.UnixNano()
}
func (q familyOrder) validTop() bool {
	t := q.Top
	if t == nil || (q.OrderType != "condition" && q.OrderType != "limit") || q.Mode != "strategy" || !bindingCode.MatchString(q.Strategy) || q.Offset != "open" || q.Filled != 0 || q.Cancel || q.Batch != 1 {
		return false
	}
	x, y, z := simTime(t.Exchange), simTime(t.Received), simTime(q.At)
	return t.Sequence > 0 && t.Sequence <= 256 && t.Bid > 0 && t.Ask > t.Bid && t.BidLots > 0 && t.AskLots > 0 && x > 0 && x <= y && y <= z && z-x <= int64(time.Second)
}

type signalRecord struct {
	overnight, conditional, consumed                                bool
	trader, strategy, account, contract, direction, purpose, market string
	lots, id                                                        int
	ticks, step                                                     int64
	scale                                                           int
	multiplier                                                      int64
	top                                                             simTop
	proof                                                           string
}

var simCurrency = regexp.MustCompile("^[A-Z0-9]{3,12}$")

// Derive the exact tick from the approved contract price, never from the
// observation. Stored pricing inputs allow the same check on a cold replay.
func (b *traderBook) nextSignal(q familyOrder, r familyDecision) (signalRecord, error) {
	var next signalRecord
	if !q.validTop() || !opsDecimal.MatchString(q.Price) || r.ticks <= 0 || !simCurrency.MatchString(r.Quote.Currency) || r.Quote.Digits < 0 || r.Quote.Digits > 9 || len(b.signals) >= 256 {
		return next, bookConflict("行情参数无效或观察次数已满")
	}
	step := new(big.Rat).Quo(rateNumber(q.Price), big.NewRat(r.ticks, 1))
	for !step.IsInt() && next.scale < 9 {
		step.Mul(step, big.NewRat(10, 1))
		next.scale++
	}
	if !step.IsInt() || !step.Num().IsInt64() || step.Sign() <= 0 {
		return next, bookConflict("行情最小变动价位无法核验")
	}
	next.step = step.Num().Int64()
	next.trader, next.strategy, next.account, next.contract, next.direction, next.purpose, next.market = q.Trader, q.Strategy, q.Account, q.Contract, q.Direction, q.Purpose, r.Quote.Market
	next.lots, next.ticks, next.multiplier = q.Lots, r.ticks, r.Quote.Multiplier
	next.overnight = q.Overnight
	next.conditional = q.OrderType == "condition"
	next.top = *q.Top
	var highest, last int
	for _, p := range b.signals {
		highest = max(highest, p.id)
		if p.contract == next.contract {
			if p.market != next.market || p.step != next.step || p.scale != next.scale || p.multiplier != next.multiplier {
				return next, bookConflict("行情合约基准已变更")
			}
			if p.top.Sequence == next.top.Sequence && p.top != next.top {
				return next, bookConflict("相同行情序号的盘口不一致")
			}
		}
		if p.trader != q.Trader || p.strategy != q.Strategy {
			continue
		}
		if p.conditional != next.conditional || p.consumed {
			return next, bookConflict("策略类型已绑定或条件已触发，重新设置请使用新编号")
		}
		if p.account != q.Account || p.contract != q.Contract || p.direction != q.Direction || p.purpose != q.Purpose || p.overnight != q.Overnight || p.lots != q.Lots || p.ticks != r.ticks {
			return next, bookConflict("策略的账户、合约或委托参数已变更")
		}
		next.id, last = p.id, p.top.Sequence
		if simTime(p.top.Exchange) > simTime(next.top.Exchange) || simTime(p.top.Received) > simTime(next.top.Received) {
			return next, bookConflict("行情时间倒退")
		}
	}
	if last+1 != next.top.Sequence {
		return next, bookConflict("策略行情序号须从 1 连续递增，重查请使用原请求编号")
	}
	if next.id == 0 {
		next.id = highest + 1
	}
	if next.id > 32 {
		return next, bookConflict("策略数量已达上限")
	}
	return next, nil
}

func (b *traderBook) applySignal(q familyOrder, r *familyDecision, input string) error {
	s, err := b.nextSignal(q, *r)
	if err != nil {
		return err
	}
	top := s.top
	fresh := 0
	if top.Sequence == 1 {
		fresh = 1
	}
	_, terms, ok := strings.Cut(input, "\n")
	if !ok {
		return errFamilyReceipt
	}
	meta := fmt.Sprintln(r.Quote.Currency, r.Quote.Digits, s.step, s.scale, strings.ReplaceAll(q.Day, "-", ""), top.Sequence, simTime(top.Exchange), simTime(top.Received), simTime(q.At), top.Bid, top.Ask, top.BidLots, top.AskLots)
	operation, label := -4, "signal"
	if s.conditional {
		operation, label = -5, "condition"
	}
	cmd := fmt.Sprintf("%d %d %d %d %d ", b.ids[b.master], operation, fresh, s.id, r.total) + meta + terms
	out, err := b.exchange(cmd, 1)
	if err != nil {
		return err
	}
	var status, token int64
	triggered := q.Direction == "buy" && top.Ask <= r.ticks || q.Direction == "sell" && top.Bid >= r.ticks
	if triggered {
		rows := []familyDecision{*r}
		if err = b.check.verify([]familyOrder{q}, rows, &out.Buffer); err != nil {
			return err
		}
		*r = rows[0]
		status = r.ownerStatus
		if r.Token != "" {
			token = b.check.sequence
		}
	} else {
		if out.String() != "observed\n" {
			return errFamilyReceipt
		}
		b.used--
		if len(b.check.remaining) == 0 {
			b.check.family = r.total
		}
		if _, ok := b.check.remaining[q.Account]; !ok {
			b.check.remaining[q.Account] = r.available
		}
		r.observed = true
		r.Reason = "行情未触发策略"
		r.Remaining = minorDisplay(b.check.remaining[q.Account], b.digits)
		r.FamilyRemaining = minorDisplay(b.check.family, b.digits)
	}
	if err = b.verifyCut(out.cut); err != nil {
		return err
	}
	var caps [3]int64
	if r.Caps != nil {
		caps, err = r.Caps.numbers()
		if err != nil {
			return err
		}
	}
	sell := 0
	if q.Direction == "sell" {
		sell = 1
	}
	ids := b.ids
	s.consumed = s.conditional && triggered
	s.proof = fmt.Sprintf("%s %d %d %s ", label, b.ownerVersion, s.id, strings.TrimSpace(meta)) + fmt.Sprintln(ids[q.Account], ids[q.Trader], ids[r.Quote.Market], ids[q.Contract], ids[r.Counter], r.CounterVersion, r.Grant, r.Revision, r.FundVersion, sell, q.Lots, r.ticks, r.available, r.margin, r.fee, q.purposeCode(), r.Quote.Multiplier, q.unitValue(*r), caps[0], caps[1], caps[2], q.overnightCode(), status, token)
	b.signals = append(b.signals, s)
	return nil
}
