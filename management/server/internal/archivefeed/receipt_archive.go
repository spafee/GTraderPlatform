package archivefeed

import (
	"fmt"
	"io"
	"math"
	"slices"
	"time"
)

// Supported MBG1 profile: one outstanding one-lot order per route, USD with
// tick 0.01, lot size 1 and multiplier 100. Reject any other reference data,
// promotions, amendments, partial fills, corrections or unfinished orders.
type receiptBatch struct {
	day, window                uint64
	accounts                   map[uint64]*receiptCash
	positions                  map[[3]uint64]int64
	routes                     []*receiptRoute
	lanes                      map[uint64]*receiptRoute
	fills                      []receiptFill
	executions                 map[uint64]bool
	maxOrder, maxPlan, maxHold uint64
	freeSlots                  []uint64
	slots                      uint64
}
type receiptCash struct{ limit, lots, turnover, held uint64 }
type receiptRoute struct {
	scope                                      [13]uint64
	cfg                                        []uint64
	first, capacity, count, feed, sent, report uint64
	slot                                       uint64
	position                                   int64
	events                                     map[uint64]bool
	indices                                    []int
	pending                                    [23]uint64
}
type receiptFill struct {
	fact  [23]uint64
	route *receiptRoute
}

func positionSign(side uint64) int64 {
	if side == 1 {
		return 1
	}
	return -1
}

func readBatch(in io.Reader, st Status) (*receiptBatch, error) {
	b := &receiptBatch{
		accounts:   make(map[uint64]*receiptCash),
		positions:  make(map[[3]uint64]int64),
		lanes:      make(map[uint64]*receiptRoute),
		executions: make(map[uint64]bool),
		fills:      make([]receiptFill, 0, st.Fills),
	}
	pins := st.Rows - 3*st.Orders
	if pins < 1 {
		return nil, ErrInvalid
	}
	var buf [Size]byte
	var config []uint64
	var prior, quotes, header uint64
	for n := int64(1); n <= st.Rows; n++ {
		if _, err := io.ReadFull(in, buf[:]); err != nil {
			return nil, err
		}
		e, err := Decode(buf[:], n, &st.Identity)
		if err != nil {
			return nil, err
		}
		var p [96]uint64
		for i := range p {
			p[i] = be.Uint64(buf[194+8*i:])
		}
		op := be.Uint64(buf[154:])
		if n <= pins {
			if n == 1 {
				header = p[0]
				if int64((header+93)/94) == pins-1 {
					pins--
				}
			}
			if op != 0 || p[0] != header || p[0] > 94*uint64(pins) || (p[0]+93)/94 != uint64(pins) {
				return nil, ErrInvalid
			}
			config = append(config, p[2:]...)
			if n == pins {
				if !zeroWords(config[p[0]:]) || !b.configure(config[:p[0]], st.Identity) {
					return nil, fmt.Errorf("%w: configuration", ErrInvalid)
				}
			}
			continue
		}
		// A close-day run has exactly one final DayClosed frame.
		if n == st.Rows && op == 8 && p[2] >= prior && p[2] != 0 {
			expected := [96]uint64{0: 8, 2: p[2], 4: p[4], 48: 10, 50: 1, 52: 99, 54: 1, 55: 1}
			if p != expected || b.day != 20241128 || p[4] != 20241129 {
				return nil, ErrInvalid
			}
			b.day = p[4]
			continue
		}
		if op == 0 || p[2] < prior || p[2] == 0 || p[3] != 0 || p[4] != 0 {
			return nil, ErrInvalid
		}
		prior = p[2]
		var valid bool
		switch {
		case op == 1 && p[48] == 3:
			valid = b.quote(p, quotes, st.Identity[2])
			quotes++
		case e.Kind == "submit":
			valid = b.submit(p)
		case e.Kind == "fill":
			valid = b.fill(p)
		}
		if !valid {
			return nil, fmt.Errorf("%w: row %d", ErrInvalid, n)
		}
	}
	if int64(len(b.fills)) != st.Fills || int64(quotes) != st.Orders {
		return nil, ErrInvalid
	}
	for _, r := range b.routes {
		if r.count == 0 || r.pending[1] != 0 {
			return nil, ErrInvalid
		}
	}
	return b, nil
}

func zeroWords(words []uint64) bool {
	for _, w := range words {
		if w != 0 {
			return false
		}
	}
	return true
}

// Header layout follows business::header in memory_business_archive_v1.cpp.
// Only the v2 capacity and v3 generation extensions are supported.
func (b *receiptBatch) configure(w []uint64, id Identity) bool {
	if len(w) < 15 || !slices.Equal(w[:4], id[:4]) || w[13] > uint64(len(w)/5) || id[2] > 1<<60 {
		return false
	}
	at := 14 + int(w[13])*5
	if at >= len(w) || w[at] == 0 || w[at] > uint64(len(w)/61) {
		return false
	}
	routes := int(w[at])
	at++
	for i := 0; i < routes; i++ {
		if len(w)-at < 61 {
			return false
		}
		c := w[at : at+55]
		s := [13]uint64(c)
		if slices.Contains(s[:], 0) || s[0] != id[0] || s[8] < 10000101 || s[8] > 99991231 || i > 0 && b.day != s[8] ||
			!slices.Equal(c[21:29], []uint64{s[0], s[10], s[11], s[12], s[1], s[9], s[2], s[3]}) ||
			c[29] < 1 || c[29] > 2 || c[31] != 1 || c[17] == 0 ||
			!slices.Equal(c[35:], []uint64{1, 1, 2, 2, 1, s[0], s[1], s[9], 1, s[2], s[3], 1, 1, 2, 1, 2, 1, 0, 100, 0}) ||
			!slices.Equal(w[at+55:at+59], []uint64{3, 'U', 'S', 'D'}) {
			return false
		}
		at += 59
		if w[at] == 0 || w[at] > 64 {
			return false
		}
		at += int(w[at]) + 1
		if at >= len(w) || w[at] != 0 {
			return false
		}
		at++
		for _, other := range b.routes {
			if other.scope == s || other.cfg[13] == c[13] || other.cfg[15] == c[15] || other.cfg[16] == c[16] {
				return false
			}
		}
		b.day = s[8]
		b.maxOrder = max(b.maxOrder, c[13])
		b.maxHold = max(b.maxHold, c[15])
		b.maxPlan = max(b.maxPlan, c[16])

		if a := b.accounts[s[1]]; a == nil {
			b.accounts[s[1]] = &receiptCash{limit: c[17]}
		} else if a.limit != c[17] {
			return false
		}
		b.routes = append(b.routes, &receiptRoute{scope: s, cfg: c, first: uint64(i), events: make(map[uint64]bool)})
	}
	if len(w)-at != routes+5 || w[at] != 0x4d424732 || w[at+1] != uint64(routes) || w[len(w)-3] != 0x4d424733 || w[len(w)-1] == 0 {
		return false
	}
	b.window = w[len(w)-1]
	lane := uint64(routes)
	for i, r := range b.routes {
		r.capacity = w[at+2+i]
		if r.capacity < 2 || r.capacity > math.MaxUint64-lane || r.capacity != r.cfg[33] || r.capacity > math.MaxUint64-r.cfg[32] {
			return false
		}
		b.lanes[r.first] = r
		r.first = lane
		lane += r.capacity - 1
	}
	_, err := time.Parse("20060102", decimal(b.day))
	return err == nil && lane == w[len(w)-2] && lane <= math.MaxUint64-max(b.maxOrder, b.maxHold, b.maxPlan)
}

func (b *receiptBatch) quote(p [96]uint64, ordinal, generation uint64) bool {
	r := b.lanes[p[1]]
	if r == nil || r.pending[1] != 0 || p[9] != r.count+1 || p[12] == 0 || p[12] != p[13] || p[13] < r.feed || p[13] > p[2] || p[2]-p[13] > r.cfg[34] ||
		p[21] != p[2] || !zeroWords(p[22:48]) || p[51] != 1 || !zeroWords(p[49:51]) || !zeroWords(p[52:94]) || p[94] != generation+ordinal/b.window {
		return false
	}
	s := r.scope
	if !slices.Equal(p[5:9], r.cfg[21:25]) || p[10] != s[2] || p[11] != s[3] || p[14] != 2 || p[15] != 1 || p[16] != b.day || int64(p[17]) <= 0 || p[17] > p[18] || p[19] == 0 || p[20] == 0 || (r.cfg[29] == 1 && p[18] > r.cfg[30]) || (r.cfg[29] == 2 && p[17] < r.cfg[30]) {
		return false
	}
	// Quote admission reserves the account and reuses the latest released slot.
	if n := len(b.freeSlots); n > 0 {
		r.slot = b.freeSlots[n-1]
		b.freeSlots = b.freeSlots[:n-1]
	} else {
		r.slot = b.slots
		b.slots++
	}
	a := b.accounts[s[1]]
	a.held++
	if p[95] != r.slot || a.held > a.limit {
		return false
	}
	r.count++
	r.feed = p[13]
	r.pending[1] = 1
	return true
}

func (b *receiptBatch) submit(p [96]uint64) bool {
	lane := p[1]
	r := b.lanes[lane]
	if r == nil || r.pending[1] != 1 || r.pending[2] != 0 || !zeroWords(p[5:48]) || !slices.Equal(p[49:60], []uint64{0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0}) || !zeroWords(p[83:]) {
		return false
	}
	f := [23]uint64(p[60:])
	c, s := r.cfg, r.scope
	order, hold, plan := c[13], c[15], c[16]
	// Generated lane, order, reservation and plan IDs advance together.
	if r.count > 1 {
		extra := lane - uint64(len(b.routes)) + 1
		order, hold, plan = b.maxOrder+extra, b.maxHold+extra, b.maxPlan+extra
	}
	if f != ([23]uint64{0, 1, plan, c[32] + r.count, s[0], s[1], order, c[14], hold, s[2], s[3], 1, hold, c[29], c[30], s[4], r.count, 0, plan, 0, 0, 1, 0}) || p[2]-r.feed > c[34] {
		return false
	}
	if r.events[f[18]] {
		return false
	}
	r.events[f[18]] = true
	r.pending = f
	r.sent = p[2]
	return true
}

func (b *receiptBatch) fill(p [96]uint64) bool {
	r := b.lanes[p[1]]
	f := [23]uint64(p[5:])
	if r == nil || r.pending[2] == 0 || f[0] != 0 || !slices.Equal(f[2:17], r.pending[2:17]) || f[17] != r.count+1 || f[21] != 1 || r.events[f[18]] || b.executions[f[19]] || !zeroWords(p[28:48]) {
		return false
	}
	sign := positionSign(f[13])
	if !zeroWords(p[60:]) || !slices.Equal(p[49:60], []uint64{0, 1, 0, f[22], 0, uint64(sign), 1, 0, 0, 0, 0}) {
		return false
	}
	r.events[f[18]] = true
	b.freeSlots = append(b.freeSlots, r.slot)
	b.executions[f[19]] = true
	r.indices = append(r.indices, len(b.fills))
	b.fills = append(b.fills, receiptFill{f, r})
	r.report = p[2]
	r.position += sign
	r.pending = [23]uint64{}
	a := b.accounts[f[5]]
	a.held--
	a.lots++
	if f[22] > (math.MaxUint64-a.turnover)/100 {
		return false
	}
	a.turnover += f[22] * 100
	b.positions[[3]uint64{f[5], f[9], f[10]}] += sign
	delete(b.lanes, p[1])
	if r.count < r.capacity {
		b.lanes[r.first+r.count-1] = r
	}
	return true
}
