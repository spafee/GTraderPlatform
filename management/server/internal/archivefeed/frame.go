// Package archivefeed separates observed frames from reconciled receipts.
// Wire layout: runtime/src/owner_archive_v1.cpp and memory_business_archive_v1.cpp.
package archivefeed

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"strconv"
)

const Size = 970 // GOA1 v1, 23 envelope words + 96 MBG1 words
var ErrInvalid = errors.New("invalid or divergent GOA1/MBG1 prefix")
var be = binary.BigEndian

type Event struct {
	Ordinal    int64  `json:"ordinal"`
	Kind       string `json:"kind"`
	Lane       string `json:"lane"`
	Account    string `json:"account"`
	Order      string `json:"order"`
	Instrument string `json:"instrument"`
	Side       string `json:"side"`
	Lots       string `json:"lots"`
	Ticks      string `json:"ticks"`
	Execution  string `json:"execution"`
}
type Identity [12]uint64

// Decode preserves identifiers as decimal strings. Ordinals include configuration
// and quote frames. Only successful submit/cancel requests and applied reports
// carry route facts. Never turn an observed quote into an order.
func Decode(b []byte, n int64, id *Identity) (Event, error) {
	var e Event
	if len(b) != Size || string(b[:4]) != "GOA1" || be.Uint32(b[4:]) != Size || be.Uint16(b[8:]) != 1 ||
		string(b[Size-4:]) != "COMT" || crc32.ChecksumIEEE(b[:Size-8]) != be.Uint32(b[Size-8:]) {
		return e, ErrInvalid
	}
	word := func(i int) uint64 { return be.Uint64(b[10+8*i:]) }
	var pins Identity
	for i := range pins {
		pins[i] = word(i)
	}
	if pins[0] == 0 || pins[1] == 0 || pins[2] == 0 || pins[3] == 0 || pins != (Identity{pins[0], pins[1], pins[2], pins[3], 0x4d424731, 1, 1, pins[3], pins[2], pins[3], 0, 0}) ||
		(*id != Identity{} && *id != pins) || n < 1 || word(12) != uint64(n) || word(13) != pins[0] || word(14) != pins[1] || word(15) != pins[2] || word(16) != uint64(n) || word(19) != 1 || word(20) != uint64(n) || word(21) != word(22) {
		return e, ErrInvalid
	}
	*id = pins
	p := func(i int) uint64 { return word(23 + i) }
	if word(18) == 0 {
		if word(17) != 0 || word(22) != 0 || p(0) == 0 || p(1) != uint64(n-1)*94 || p(1) >= p(0) {
			return e, ErrInvalid
		}
		return e, nil
	}
	if word(18) != p(0) || p(0) > 12 || p(1) == ^uint64(0) || word(17) != p(1)+1 || word(22) != p(2) || p(48) > 15 {
		return e, ErrInvalid
	}
	base := 60 // result: step, eleven lane balance words, route fact
	switch {
	case p(0) == 3 && p(48) == 5:
		if p(base+1) != 1 {
			return e, ErrInvalid
		}
	case p(0) == 4 && p(48) == 6:
		if p(base+1) != 4 {
			return e, ErrInvalid
		}
	case p(0) == 5 && p(48) == 7:
		base = 5 // input: op, lane, time, peer, id, route fact
		if p(6) != 2 && p(6) != 3 && p(6) != 5 && p(6) != 6 {
			return e, ErrInvalid
		}
	default:
		return e, nil
	}
	f := func(i int) uint64 { return p(base + i) }
	if f(4) != pins[0] || f(5) == 0 || f(6) == 0 || f(10) == 0 || f(11) == 0 || f(13) < 1 || f(13) > 2 {
		return e, ErrInvalid
	}
	// MemoryRouteWordsV1 shape checks, without claiming session or delivery authority.
	for _, i := range [...]int{2, 3, 7, 8, 9, 12, 15, 16, 18} {
		if f(i) == 0 {
			return e, ErrInvalid
		}
	}
	if int64(f(14)) <= 0 || f(21) > f(11) || (f(1) != 3 && (f(19) != 0 || f(22) != 0)) {
		return e, ErrInvalid
	}
	if base == 5 && f(17) < 2 {
		return e, ErrInvalid
	}
	switch f(1) {
	case 1:
		if f(17) != 0 || f(20) != 0 || f(21) != f(11) {
			return e, ErrInvalid
		}
	case 2, 6:
		if f(20) != 0 || f(21) != 0 {
			return e, ErrInvalid
		}
	case 3:
		if f(20) != 0 || int64(f(22)) <= 0 || (f(13) == 1 && f(22) > f(14)) || (f(13) == 2 && f(22) < f(14)) {
			return e, ErrInvalid
		}
	case 4:
		if f(17) != 0 || f(21) != 0 || f(20) != f(18) {
			return e, ErrInvalid
		}
	case 5:
		if f(20) == 0 || f(21) == 0 {
			return e, ErrInvalid
		}
	}
	str := func(v uint64) string { return strconv.FormatUint(v, 10) }
	e = Event{Ordinal: n, Kind: [...]string{"", "submit", "accepted", "fill", "cancel_request", "cancelled", "rejected"}[f(1)], Lane: str(p(1)), Account: str(f(5)), Order: str(f(6)), Instrument: str(f(10)), Side: [...]string{"", "buy", "sell"}[f(13)]}
	switch e.Kind {
	case "submit":
		e.Lots = str(f(11))
		e.Ticks = strconv.FormatInt(int64(f(14)), 10)
	case "fill":
		if f(19) == 0 || f(21) == 0 {
			return Event{}, ErrInvalid
		}
		e.Lots = str(f(21))
		e.Ticks = strconv.FormatInt(int64(f(22)), 10)
		e.Execution = str(f(19))
	}
	return e, nil
}
