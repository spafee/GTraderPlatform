package main

import "strings"

// Reconstruct from the immutable receipt chain on the reader only. The
// sequence belongs to the simulation, never to an external exchange.
type executionPicture struct {
	orderPicture
	Sequence    int    `json:"sequence"`
	Phase       string `json:"phase"`
	Delta       int    `json:"delta"`
	DeltaFee    string `json:"deltaFee"`
	DeltaMargin string `json:"deltaMargin"`
}

func executionAmount(current, previous string) (string, bool) {
	_, fraction, _ := strings.Cut(current, ".")
	digits := len(fraction)
	now, err := minorValue(current, digits)
	if err != nil || now < 0 {
		return "", false
	}
	if previous == "" {
		return current, true
	}
	before, err := minorValue(previous, digits)
	if err != nil || before < 0 || before > now {
		return "", false
	}
	return minorDisplay(now-before, digits), true
}

func executionPage(history []*orderChange, page int) ([]executionPicture, int, bool) {
	type key struct {
		trader, request string
		row             int
	}
	prior := map[key]*orderChange{}
	type pair struct{ event, before *orderChange }
	var fills []pair
	// Traverse oldest first to pair interleaved orders, then paginate by
	// newest receipt, including when a previous fill is on another page.
	for i := len(history) - 1; i >= 0; i-- {
		e := history[i]
		r := e.item
		k := key{r.Trader, r.Request, r.Row}
		prev := prior[k]
		prior[k] = e
		done := 0
		if prev != nil {
			done = prev.item.Executed
		}
		if r.Executed < done || r.Executed > r.Lots {
			return nil, 0, false
		}
		if r.Executed > done {
			fills = append(fills, pair{e, prev})
		}
	}
	out := make([]executionPicture, 0, orderPageSize)
	for i := len(fills) - 1 - (page-1)*orderPageSize; i >= 0 && len(out) < orderPageSize; i-- {
		f := fills[i]
		r := f.event.item
		x := executionPicture{orderPicture: r, Sequence: f.event.sequence, Phase: "initial", Delta: r.Executed}
		var fee, margin string
		if f.before != nil {
			b := f.before.item
			fee, margin = b.Fee, b.Margin
			if fee == "" || margin == "" {
				return nil, 0, false
			}
			x.Delta -= b.Executed
			x.Phase = "fill"
			if b.State == "pending" {
				x.Phase = "pending"
				if r.State == "cancelled" {
					x.Phase = "confirm"
				}
			}
		}
		var ok bool
		if x.DeltaFee, ok = executionAmount(r.Fee, fee); !ok {
			return nil, 0, false
		}
		if x.DeltaMargin, ok = executionAmount(r.Margin, margin); !ok {
			return nil, 0, false
		}
		out = append(out, x)
	}
	return out, len(fills), true
}
