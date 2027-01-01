package marketwire

import (
	"crypto/sha256"
	"fmt"
	"strconv"
	"strings"
)

type RevisionDay struct {
	// Only the first row carries a signed change. Bill.Adjustment is
	// cumulative on each business date, including earlier corrections.
	Delta           int64 `json:",omitempty"`
	Terms           Terms
	PreviousVersion string
	Bill            Settlement
}

const MaxRevisionDays = 2048

// Evidence reproduces the owner's canonical settlement record. Neither dates
// nor variable text are interpolated into this numeric portion of the pipe.
func (a Settlement) Evidence() string {
	line := fmt.Sprintf("first=%d|cutoff=%d|segments=%d|lots=%d|fee_cents=%d|margin_cents=%d|mark_ticks=%d|opening=%d|prior_lots=%d|prior_ticks=%d|opened=%d|close_today=%d|close_yesterday=%d|closed_pnl=%d|mtm_pnl=%d|balance=%d|settled_available=%d|position=%d",
		a.First, a.Through, a.Segments, a.Lots, a.Fee, a.Margin, a.MarkTicks, a.Opening, a.PriorLots, a.PriorTicks, a.Opened, a.CloseToday, a.CloseYesterday, a.ClosePnL, a.MarkPnL, a.Balance, a.Available, a.Position)
	if a.Adjustment != 0 {
		line += "|adjustment=" + strconv.FormatInt(a.Adjustment, 10)
	}
	return line
}
func EncodeChain(days []RevisionDay) string {
	parts := make([]string, len(days))
	for i, d := range days {
		parts[i] = fmt.Sprintf("%s@%d@%s@%s", d.Terms.Token(), d.Bill.Through, d.PreviousVersion, d.Bill.Evidence())
		if d.Delta != 0 {
			parts[i] += "@" + strconv.FormatInt(d.Delta, 10)
		}
	}
	return strings.Join(parts, ";")
}
func ChainID(days []RevisionDay) string {
	return fmt.Sprintf("%x", sha256.Sum256([]byte(EncodeChain(days))))
}
func (q Request) Valid() bool {
	if !q.Key.Valid() || q.RequireCarry != (q.Action == "publish" || q.Action == "revise") {
		return false
	}
	if q.Action == "publish" {
		if len(q.Rows) != 0 || len(q.Expected) > 1024 {
			return false
		}
		parts := strings.SplitN(q.Expected, "|", 3)
		if len(parts) != 3 {
			return false
		}
		r := Receipt{Key: q.Key, Generation: strings.TrimPrefix(parts[1], "cutoff="), Evidence: q.Expected}
		bill, ok := r.Settlement()
		return ok && bill.Adjustment == 0 && bill.Evidence() == q.Expected
	}
	if q.Action != "revise" {
		return len(q.Rows) == 0
	}
	if len(q.Rows) == 0 || len(q.Rows) > MaxRevisionDays || q.Chain != ChainID(q.Rows) {
		return false
	}
	for i, d := range q.Rows {
		if d.Delta < -MaxPosition || d.Delta > MaxPosition || (i > 0 && d.Delta != 0) {
			return false
		}
		if !positive(d.PreviousVersion) || !d.Terms.SameInstrument(q.Current) || !validDate(d.Terms.Day) || !d.Terms.valid(d.Terms.Day, true) {
			return false
		}
		if i > 0 {
			p := q.Rows[i-1]
			if d.Terms.Day <= p.Terms.Day || d.Bill.First-1 != p.Bill.Through || d.Bill.PriorLots != p.Bill.Position || d.Bill.Opening != p.Bill.Balance || d.Bill.PriorTicks != p.Bill.MarkTicks {
				return false
			}
		}
		r := Receipt{Key: Key{Current: d.Terms}, Generation: strconv.FormatInt(d.Bill.Through, 10), Evidence: d.Bill.Evidence()}
		if _, ok := r.Settlement(); !ok {
			return false
		}
	}
	last := q.Rows[len(q.Rows)-1]
	return last.Terms == q.Current && last.Bill.Evidence() == q.Expected
}
func (r *Receipt) DecodeRevision(raw string) bool {
	data := strings.SplitN(raw, "|", 4)
	if len(data) != 4 || data[0] != "revision="+strconv.FormatInt(r.Previous+1, 10) {
		return false
	}
	values, ok := numbers(data[1]+"|"+data[2], "active_version available")
	if !ok || values[0] <= 0 || values[1] < 0 {
		return false
	}
	r.ActiveVersion = strconv.FormatInt(values[0], 10)
	r.Available = values[1]
	r.Applied = r.Previous + 1
	return r.decodeCarry(data[3])
}

// PositionConflict is emitted only before mutation by the trading owner when
// a change conflicts with existing closes, reservations or capacity.
func (r Receipt) PositionConflict(k Key) bool {
	return r.Key == k && k.Action == "revise" && k.Valid() && r.Code == "position_conflict" &&
		r.Evidence == "" && r.Applied == 0 && !r.At.IsZero() && validDate(r.ActiveDay) &&
		r.ActiveDay >= k.Day && (r.Fills == "0" || positive(r.Fills)) && positive(r.Generation)
}
