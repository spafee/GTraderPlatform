package main

import (
	"cmp"
	"slices"
	"strconv"
)

// Quantities belong to the immutable book snapshot, even if management
// has since replaced its policy. Never reconstruct current caps from orders.
type contractUsage struct {
	Contract string `json:"contract"`
	Opened   int64  `json:"opened"`
	Working  int64  `json:"working"`
	Position int64  `json:"position"`
	quantityUsage
	GrossLeft string `json:"grossLeft,omitempty"`
	DayLeft   string `json:"dayLeft,omitempty"`
}

func (p fundPicture) quantities(id string, positions []positionPicture) ([]contractUsage, bool) {
	sums := map[string]*contractUsage{}
	get := func(c string) *contractUsage {
		if sums[c] == nil {
			sums[c] = &contractUsage{Contract: c}
		}
		return sums[c]
	}
	for _, pos := range positions {
		get(pos.Contract).Position += int64(pos.Lots)
	}
	for _, f := range p.facts {
		if f.key.account != id || f.closing {
			continue
		}
		if f.executed < 0 || f.working < 0 {
			return nil, false
		}
		u := get(f.key.contract)
		u.Opened += int64(f.executed)
		u.Working += int64(f.working)
	}
	out := make([]contractUsage, 0, len(sums))
	for c, v := range sums {
		actual, ok := p.quantitiesByKey[[2]string{id, c}]
		if !ok || v.Position > v.Opened || actual.Gross != v.Position+v.Working || actual.Day != v.Opened+v.Working {
			return nil, false
		}
		v.quantityUsage = actual
		out = append(out, *v)
	}
	for k, v := range p.quantitiesByKey {
		if k[0] == id && sums[k[1]] == nil && v != (quantityUsage{}) {
			return nil, false
		}
	}
	slices.SortFunc(out, func(a, b contractUsage) int { return cmp.Compare(a.Contract, b.Contract) })
	return out, true
}

func compareLimits(rows []contractUsage, g *mandateEntry, rev int64) bool {
	if g == nil || g.Receipt == "" || g.Revision != rev {
		return false
	}
	caps, err := g.Policy.numbers()
	if err != nil {
		return false
	}
	for i := range rows {
		r := &rows[i]
		if caps[1] > 0 {
			r.GrossLeft = strconv.FormatInt(max(0, caps[1]-r.Gross), 10)
		}
		if caps[2] > 0 {
			r.DayLeft = strconv.FormatInt(max(0, caps[2]-r.Day), 10)
		}
	}
	return true
}
