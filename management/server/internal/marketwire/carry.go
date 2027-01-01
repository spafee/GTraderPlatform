package marketwire

import (
	"strconv"
	"strings"
)

func (r *Receipt) decodeCarry(raw string) bool {
	carry, bill, ok := strings.Cut(raw, "|first=")
	if !ok {
		return false
	}
	r.Carry, r.Evidence = carry, "first="+bill
	return r.validCarry()
}

// The private simulator runs one long-only ledger per stream. Do not
// reprice surviving segments using the latest tariff. They retain their
// own commissions and reservations even across several delayed closes.
func (r Receipt) validCarry() bool {
	bill, ok := r.Settlement()
	if !ok || r.Evidence != r.Expected {
		return false
	}
	v, ok := numbers(r.Carry, "base settled_lots tail_lots tail_held tail_fee tail_margin tail_frozen tail_frozen_fee carried live_position book_revision tail_position")
	if !ok || v[0] != bill.Available || v[8] != bill.Position || v[9] > MaxPosition || (r.Action == "revise" && v[10] != r.Applied) {
		return false
	}
	for _, n := range v[1:11] {
		if n < 0 {
			return false
		}
	}
	fills, err := strconv.ParseInt(r.Fills, 10, 64)
	if err != nil || fills < 0 || v[1] < bill.Lots || fills-v[1] != v[2] {
		return false
	}
	delta := v[9] - v[8]
	if delta != v[11] {
		return false
	}
	if delta < 0 {
		delta = -delta
	}
	if delta > v[2] || (v[2]-delta)%2 != 0 || (v[3] == 0 && (v[6] != 0 || v[7] != 0)) || (v[2] == 0 && (v[4] != 0 || v[5] != 0)) {
		return false
	}
	credit := max(int64(0), bill.Available)
	for _, cost := range v[4:8] {
		credit -= min(credit, cost)
	}
	return r.Available == credit
}
