package main

import "math/big"

// Per filled instruction, grouped on the route and contract at acceptance.
// A single cumulative receipt may include several partial executions.
type performanceKey struct {
	Account        string `json:"account"`
	Trader         string `json:"trader"`
	Market         string `json:"market"`
	Product        string `json:"product"`
	Contract       string `json:"contract"`
	Counter        string `json:"counter"`
	CounterVersion string `json:"counterVersion"`
}
type deskPerformance struct {
	performanceKey
	Lines    int    `json:"lines"`
	Executed int    `json:"executed"`
	Closed   int    `json:"closed"`
	Fee      string `json:"fee"`
	Realized string `json:"realized"`
	Net      string `json:"net"`
}

// Read only an immutable picture, never the active inventory. Unknown or
// inconsistent amounts invalidate the summary without hiding the order view.
func (s *deskPicture) performance(bases bookBases, currency string, digits int) []deskPerformance {
	type total struct {
		row       deskPerformance
		fees, pnl big.Int
	}
	sums := map[performanceKey]*total{}
	ordered := []*total{}
	valid := true
	s.visitFamily(bases, currency, func(e *orderChange) {
		r := e.item
		if r.Executed == 0 {
			return
		}
		if r.Executed < 0 || r.Executed > r.Lots || r.Currency != currency || r.Evidence == nil || r.Counter == "" || r.Evidence.CounterVersion == "" {
			valid = false
			return
		}
		fee, err := minorValue(r.Fee, digits)
		if err != nil || fee < 0 {
			valid = false
			return
		}
		var gain int64
		closed := 0
		switch r.Offset {
		case "close", "closeToday":
			gain, err = minorValue(r.Realized, digits)
			if err != nil {
				valid = false
				return
			}
			closed = r.Executed
		case "open":
		default:
			valid = false
			return
		}
		key := performanceKey{e.account, r.Trader, r.Evidence.Market, r.Evidence.Product, r.Contract, r.Counter, r.Evidence.CounterVersion}
		v := sums[key]
		if v == nil {
			v = &total{row: deskPerformance{performanceKey: key}}
			sums[key] = v
			ordered = append(ordered, v)
		}
		v.row.Lines++
		v.row.Executed += r.Executed
		v.row.Closed += closed
		v.fees.Add(&v.fees, big.NewInt(fee))
		v.pnl.Add(&v.pnl, big.NewInt(gain))
	})
	if !valid {
		return nil
	}
	money := func(n *big.Int) string {
		return new(big.Rat).Quo(new(big.Rat).SetInt(n), scaleMinor(digits)).FloatString(digits)
	}
	out := make([]deskPerformance, 0, len(ordered))
	for _, v := range ordered {
		v.row.Fee = money(&v.fees)
		v.row.Realized = money(&v.pnl)
		v.row.Net = money(new(big.Int).Sub(&v.pnl, &v.fees))
		out = append(out, v.row)
	}
	return out
}
