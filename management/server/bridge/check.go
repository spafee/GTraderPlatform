// Package bridge connects to the single-purpose offline simulation adapter.
package bridge

import (
	"errors"
	"strconv"
	"strings"
	"time"
)

// The ID mapping and economic terms are fixed in the compiled offline source.
// Reject an unknown source instead of treating its data as a new mapping.
func Check(s *Snapshot, day string) error {
	t, err := time.Parse(time.DateOnly, day)
	code, e := strconv.ParseUint(strings.ReplaceAll(day, "-", ""), 10, 64)
	if s == nil || err != nil || e != nil || t.Year() < 2000 || t.Year() > 2099 || s.Day != code || s.Generation != code*100 || s.Segment != s.Generation ||
		s.Tenant != 1 || s.Partition != 99 || s.Revision != 11 || s.Consumer != 18 || s.Cutoff == 0 || s.Cutoff != s.Published || s.Archive != s.Cutoff ||
		s.Verified != s.Cutoff || s.Receiver != 0 || s.Payload == 0 || s.Payload > 65536 || s.Account != 10 || s.Order != 902 || s.Venue != 7 || s.Instrument != 99 ||
		s.Event != 701 || s.Fill != 501 || s.Lots != 1 || s.Price != 99 || s.Opening != 100000000 || s.Margin != 100 || s.Fee != 2 {
		return errors.New("模拟平台身份、来源截止或经济条款不符")
	}
	stamp, err := strconv.ParseUint(s.Receipt, 10, 64)
	if err != nil || s.State == "confirmed" && stamp == 0 || s.State == "prepared" && stamp != 0 {
		return errors.New("消费回执不完整")
	}
	switch s.State {
	case "prepared", "confirmed", "rejected", "conflict", "unknown":
		return nil
	}
	return errors.New("未知平台状态")
}
