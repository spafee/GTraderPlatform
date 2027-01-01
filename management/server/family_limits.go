package main

import "strconv"

// Empty fields add no cap to the existing market, permission and funding
// checks. Explicit zero or malformed text may never silently clear a limit.
type quantityLimits struct {
	OrderLots string `json:"orderLots,omitempty"`
	GrossLots string `json:"grossLots,omitempty"`
	DayLots   string `json:"dayLots,omitempty"`
}

func (c quantityLimits) numbers() ([3]int64, error) {
	var out [3]int64
	for i, text := range []string{c.OrderLots, c.GrossLots, c.DayLots} {
		if text == "" {
			continue
		}
		n, err := strconv.ParseInt(text, 10, 64)
		if err != nil || n <= 0 || n > 999999999 || strconv.FormatInt(n, 10) != text {
			return out, mandateError("数量上限请留空或填写 1 至 999999999 的整数手数")
		}
		out[i] = n
	}
	return out, nil
}

type quantityUsage struct {
	Gross int64 `json:"gross"`
	Day   int64 `json:"day"`
}

func (u quantityUsage) check(c [3]int64, q familyOrder) (int64, string) {
	n := int64(q.Lots)
	switch {
	case c[0] > 0 && n > c[0]:
		return 4, "超过单笔手数上限"
	case !q.closing() && c[1] > 0 && u.Gross+n > c[1]:
		return 5, "超过本户合约持仓上限"
	case !q.closing() && c[2] > 0 && u.Day+n > c[2]:
		return 6, "超过本户合约当日开仓上限"
	}
	return 0, ""
}

func (v *familyCheck) releaseQuantity(q familyOrder, filled, cancelled int) error {
	key := [2]string{q.Account, q.Contract}
	u := v.usage[key]
	if q.closing() {
		u.Gross -= int64(filled)
	} else {
		u.Gross -= int64(cancelled)
		u.Day -= int64(cancelled)
	}
	if u.Gross < 0 || u.Day < u.Gross {
		return errFamilyReceipt
	}
	v.usage[key] = u
	return nil
}
