package marketwire

import (
	"fmt"
	"math"
	"math/big"
	"regexp"
	"strconv"
	"strings"
)

// Terms are prepared on the control plane. Monetary integers are in minor
// currency units. The mark and exact margin ratio are set only at cutoff.
type Terms struct {
	Version, Account, Contract, Currency                           string
	Digits                                                         int
	TickCoefficient                                                int64
	TickScale                                                      int
	Multiplier, Opening, FillTicks, MarkTicks, RiskMargin, OpenFee int64
	CloseToday, CloseYesterday                                     string
	Numerator, Denominator                                         int64
	Rounding, Day                                                  string
}

var (
	accountRE  = regexp.MustCompile("^[0-9]{6,18}$")
	currencyRE = regexp.MustCompile("^[A-Z]{3}$")
)

func validFee(s string) bool {
	if s == "-" {
		return true
	}
	n, e := strconv.ParseInt(s, 10, 64)
	return e == nil && n >= 0 && strconv.FormatInt(n, 10) == s
}

// Reservation is the maximum authorized one-lot charge until settlement.
// A missing closing tariff disables that action and is not a free close.
func (t Terms) Reservation() (int64, bool) {
	fee := t.OpenFee
	for _, value := range []string{t.CloseToday, t.CloseYesterday} {
		if !validFee(value) {
			return 0, false
		}
		if value != "-" {
			n, _ := strconv.ParseInt(value, 10, 64)
			fee = max(fee, n)
		}
	}
	if t.OpenFee < 0 || t.RiskMargin <= 0 || t.RiskMargin > math.MaxInt64-fee {
		return 0, false
	}
	return t.RiskMargin + fee, true
}
func (t Terms) ValidMarked() bool { return validDate(t.Day) && t.valid(t.Day, true) }

func (t Terms) valid(day string, marked bool) bool {
	if !positive(t.Version) || !accountRE.MatchString(t.Account) || strings.Trim(t.Account, "0") == "" || !market.MatchString(t.Contract) || !currencyRE.MatchString(t.Currency) || t.Day != day {
		return false
	}
	if t.Digits < 0 || t.Digits > 8 || t.TickScale < 0 || t.TickScale > 8 || t.TickCoefficient <= 0 || t.Multiplier <= 0 || t.Opening <= 0 || t.FillTicks < 2 || t.FillTicks == math.MaxInt64 {
		return false
	}
	if _, ok := t.Reservation(); !ok {
		return false
	}
	if _, err := strconv.ParseInt(t.Version, 10, 64); err != nil {
		return false
	}
	// The simulator books exact minor units, with up to 1536 fills per segment.
	scale := func(n int) *big.Int { return new(big.Int).Exp(big.NewInt(10), big.NewInt(int64(n)), nil) }
	unit := new(big.Int).Mul(big.NewInt(t.TickCoefficient), big.NewInt(t.Multiplier))
	unit.Mul(unit, scale(t.Digits))
	var rest big.Int
	unit.QuoRem(unit, scale(t.TickScale), &rest)
	if rest.Sign() != 0 || !unit.Mul(unit, big.NewInt(max(t.FillTicks, t.MarkTicks))).Mul(unit, big.NewInt(1536)).IsUint64() {
		return false
	}
	if t.Rounding != "half_up" && t.Rounding != "truncate" && t.Rounding != "half_even" {
		return false
	}
	if marked {
		return t.MarkTicks > 0 && t.Numerator > 0 && t.Denominator > 0
	}
	return t.MarkTicks == 0 && t.Numerator == 0 && t.Denominator == 1
}
func (t Terms) SameInstrument(n Terms) bool {
	return t.Account == n.Account && t.Contract == n.Contract && t.Currency == n.Currency && t.Digits == n.Digits && t.TickScale == n.TickScale && t.TickCoefficient == n.TickCoefficient && t.Multiplier == n.Multiplier && t.Opening == n.Opening && t.Rounding == n.Rounding
}
func (t Terms) Token() string {
	return fmt.Sprintf("%s,%s,%s,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%s,%d,%d,%s,%s", t.Version, t.Account, t.Contract, t.Currency, t.Digits, t.TickCoefficient, t.TickScale, t.Multiplier, t.Opening, t.FillTicks, t.MarkTicks, t.RiskMargin, t.OpenFee, t.CloseToday, t.CloseYesterday, t.Numerator, t.Denominator, t.Rounding, strings.ReplaceAll(t.Day, "-", ""))
}
func (k Key) HasTerms() bool {
	return k.Current.Version != k.Following.Version && k.Current.valid(k.Day, true) && k.Following.valid(k.Next, false) && k.Current.SameInstrument(k.Following) && k.Current.MarkTicks == k.Following.FillTicks
}

const MaxPosition int64 = 1_000_000_000

// Adjustment is an end-of-day movement valued at that day's mark. It never
// contributes to execution volume, closing offsets or that day's gains.
type Settlement struct {
	Adjustment                                                                                                          int64 `json:",omitempty"`
	First, Through, Segments, Lots, Fee, Margin, MarkTicks                                                              int64
	Opening, PriorLots, PriorTicks, Opened, CloseToday, CloseYesterday, ClosePnL, MarkPnL, Balance, Available, Position int64
}

func numbers(raw string, names string) ([]int64, bool) {
	parts := strings.Split(raw, "|")
	keys := strings.Fields(names)
	if len(parts) != len(keys) {
		return nil, false
	}
	values := make([]int64, len(keys))
	for i, k := range keys {
		value, ok := strings.CutPrefix(parts[i], k+"=")
		n, e := strconv.ParseInt(value, 10, 64)
		if !ok || e != nil || strconv.FormatInt(n, 10) != value {
			return nil, false
		}
		values[i] = n
	}
	return values, true
}

// Decode only canonical, complete receipts. The first four fields describe
// the live owner, which can already be several days ahead of this batch.
func (r *Receipt) DecodeControl(s string) bool {
	fields := strings.SplitN(s, "|", 5)
	if len(fields) < 4 || fields[0] != "version="+r.Current.Version || fields[1] != "next_version="+r.Following.Version {
		return false
	}
	live, ok := numbers(strings.Join(fields[2:4], "|"), "active_version available")
	if !ok || live[0] <= 0 {
		return false
	}
	r.ActiveVersion = strconv.FormatInt(live[0], 10)
	r.Available = live[1]
	if r.Action == "publish" {
		return len(fields) == 5 && r.decodeCarry(fields[4])
	}
	if len(fields) == 5 {
		r.Evidence = fields[4]
	}
	return true
}
func (r Receipt) Settlement() (Settlement, bool) {
	base, raw, adjusted := strings.Cut(r.Evidence, "|adjustment=")
	var adjustment int64
	if adjusted {
		var err error
		adjustment, err = strconv.ParseInt(raw, 10, 64)
		if err != nil || adjustment == 0 || adjustment < -MaxPosition || adjustment > MaxPosition || strconv.FormatInt(adjustment, 10) != raw {
			return Settlement{}, false
		}
	}
	v, ok := numbers(base, "first cutoff segments lots fee_cents margin_cents mark_ticks opening prior_lots prior_ticks opened close_today close_yesterday closed_pnl mtm_pnl balance settled_available position")
	if !ok {
		return Settlement{}, false
	}
	a := Settlement{adjustment, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17]}
	for _, i := range []int{0, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 17} {
		if v[i] < 0 {
			return Settlement{}, false
		}
	}
	return a, a.Position <= MaxPosition && a.PriorLots <= MaxPosition && a.Lots <= 3072 &&
		a.Opened <= a.Lots && a.CloseToday <= a.Opened && a.CloseYesterday <= a.PriorLots &&
		a.Lots == a.Opened+a.CloseToday+a.CloseYesterday &&
		a.Position == a.PriorLots+a.Opened-a.CloseToday-a.CloseYesterday+a.Adjustment &&
		a.First > 0 && a.Through >= a.First && a.Through-a.First < 2 && a.Segments == a.Through-a.First+1 && a.MarkTicks == r.Current.MarkTicks && strconv.FormatInt(a.Through, 10) == r.Generation
}
