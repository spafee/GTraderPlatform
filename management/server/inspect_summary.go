package main

import (
	"maps"
	"strconv"
)

// The inspector emits one contiguous block per term. Check the terminal
// projection while streaming the existing COPY, without retaining past rows.
type inspectionTotals struct {
	term, generation, day, cut, receipt     string
	segments, confirmed, unknown, conflicts int64
	orders, fills, working, unsettled       uint64
}

func (s *inspectionTotals) add(row map[string]string) bool {
	if row["term"] == "" || row["generation"] == "" || row["day"] == "" {
		return false
	}
	if row["term"] != s.term {
		if row["term"] != strconv.FormatInt(s.segments+1, 10) || row["kind"] != "funds" {
			return false
		}
		s.term, s.generation, s.day, s.cut, s.receipt = row["term"], row["generation"], row["day"], row["cut"], row["receipt"]
		s.segments++
		switch s.receipt {
		case "confirmed":
			s.confirmed++
		case "unknown":
			s.unknown++
		case "conflict":
			s.conflicts++
		default:
			return false
		}
	} else if row["generation"] != s.generation || row["day"] != s.day || row["cut"] != s.cut || row["receipt"] != s.receipt {
		return false
	}
	switch row["kind"] {
	case "funds":
		working, w := strconv.ParseUint(row["working"], 10, 64)
		filled, f := strconv.ParseUint(row["filled"], 10, 64)
		if w != nil || f != nil || working > ^uint64(0)-s.working {
			return false
		}
		s.working += working
		if s.receipt != "confirmed" {
			if filled > ^uint64(0)-s.unsettled {
				return false
			}
			s.unsettled += filled
		}
	case "order":
		s.orders++
	case "effective":
		// Reversed lines still count, even when their effective lots are zero.
		s.fills++
	case "cost", "position", "submit", "accepted", "fill", "cancel_request", "cancelled", "rejected":
	default:
		return false
	}
	return true
}

// An absent closing proof can freeze a run even with every receipt confirmed.
// Old readers supplied only four fields. Never manufacture missing totals.
func (s *inspectionTotals) validate(end map[string]string) (map[string]string, error) {
	if s.segments == 0 || (end["frozen"] != "1" && (end["frozen"] != "0" || s.segments != s.confirmed)) {
		return nil, errObservation
	}
	want := map[string]string{"kind": "end", "segments": strconv.FormatInt(s.segments, 10),
		"confirmed": strconv.FormatInt(s.confirmed, 10), "frozen": end["frozen"]}
	if maps.Equal(end, want) {
		return nil, nil
	}
	want["basis"] = "segment_projection"
	want["orders"] = strconv.FormatUint(s.orders, 10)
	want["fills"] = strconv.FormatUint(s.fills, 10)
	want["unknown"] = strconv.FormatInt(s.unknown, 10)
	want["conflicts"] = strconv.FormatInt(s.conflicts, 10)
	want["frozen_lots"] = strconv.FormatUint(s.working, 10)
	want["unsettled_lots"] = strconv.FormatUint(s.unsettled, 10)
	if !maps.Equal(end, want) {
		return nil, errObservation
	}
	return want, nil
}
