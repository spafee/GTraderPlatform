package marketwire

import (
	"crypto/sha256"
	"fmt"
	"strconv"
	"strings"
)

type RevisionDay struct {
	Terms           Terms
	PreviousVersion string
	Bill            Settlement
}

const MaxRevisionDays = 512

// Evidence reproduces the owner's canonical settlement record. Neither dates
// nor variable text are interpolated into this numeric portion of the pipe.
func (a Settlement) Evidence() string {
	return fmt.Sprintf("first=%d|cutoff=%d|segments=%d|lots=%d|fee_cents=%d|margin_cents=%d|mark_ticks=%d|opening=%d|prior_lots=%d|prior_ticks=%d|opened=%d|close_today=%d|close_yesterday=%d|closed_pnl=%d|mtm_pnl=%d|balance=%d|settled_available=%d|position=%d",
		a.First, a.Through, a.Segments, a.Lots, a.Fee, a.Margin, a.MarkTicks, a.Opening, a.PriorLots, a.PriorTicks, a.Opened, a.CloseToday, a.CloseYesterday, a.ClosePnL, a.MarkPnL, a.Balance, a.Available, a.Position)
}
func EncodeChain(days []RevisionDay) string {
	parts := make([]string, len(days))
	for i, d := range days {
		parts[i] = fmt.Sprintf("%s@%d@%s@%s", d.Terms.Token(), d.Bill.Through, d.PreviousVersion, d.Bill.Evidence())
	}
	return strings.Join(parts, ";")
}
func ChainID(days []RevisionDay) string {
	return fmt.Sprintf("%x", sha256.Sum256([]byte(EncodeChain(days))))
}
func (q Request) Valid() bool {
	if !q.Key.Valid() {
		return false
	}
	if q.Action != "revise" {
		return len(q.Rows) == 0
	}
	if len(q.Rows) == 0 || len(q.Rows) > MaxRevisionDays || q.Chain != ChainID(q.Rows) {
		return false
	}
	for i, d := range q.Rows {
		if !positive(d.PreviousVersion) || !d.Terms.SameInstrument(q.Current) || !validDate(d.Terms.Day) || !d.Terms.valid(d.Terms.Day, true) {
			return false
		}
		if i > 0 && (d.Terms.Day <= q.Rows[i-1].Terms.Day || d.Bill.First-1 != q.Rows[i-1].Bill.Through) {
			return false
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
	if !ok || values[0] <= 0 || values[1] < 0 || data[3] != r.Expected {
		return false
	}
	r.ActiveVersion = strconv.FormatInt(values[0], 10)
	r.Available = values[1]
	r.Evidence = data[3]
	r.Applied = r.Previous + 1
	return true
}
