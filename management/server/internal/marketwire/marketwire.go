// Package marketwire is the private control protocol for the offline simulator.
// It cannot address orders, account balances, external routes or production.
package marketwire

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"net"
	"regexp"
	"strconv"
	"strings"
	"time"
)

type Key struct {
	Previous                                  int64
	Prepared                                  bool
	Chain, Expected                           string
	Market, Day, Next, Version, Action, Nonce string
	Current, Following                        Terms
}
type Request struct {
	Key
	Lookup bool
	Rows   []RevisionDay `json:",omitempty"`
}
type Receipt struct {
	Carry   string `json:",omitempty"`
	Applied int64
	Key
	ActiveDay, Fills, Generation, Code, Evidence string
	At                                           time.Time
	ActiveVersion                                string
	Available                                    int64
}

var (
	market = regexp.MustCompile("^[A-Z][A-Z0-9._-]{0,23}$")
	nonce  = regexp.MustCompile("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$")
)

func validDate(d string) bool {
	t, e := time.Parse(time.DateOnly, d)
	return e == nil && t.Year() >= 1000
}
func positive(s string) bool {
	n, e := strconv.ParseUint(s, 10, 64)
	return e == nil && n > 0 && strconv.FormatUint(n, 10) == s
}
func (k Key) Valid() bool {
	switch k.Action {
	case "revise":
		return k.Previous >= 0 && k.Previous < 1<<62 && k.Current.valid(k.Day, true) && k.Following == (Terms{}) && len(k.Chain) == 64 && k.Expected != "" && market.MatchString(k.Market) && nonce.MatchString(k.Nonce) && validDate(k.Day) && validDate(k.Next) && k.Next > k.Day && positive(k.Version)
	case "cutoff", "roll", "settle", "publish":
		if k.Previous != 0 || k.Prepared || k.Chain != "" || (k.Action != "publish" && k.Expected != "") {
			return false
		}
	default:
		return false
	}
	return k.HasTerms() && market.MatchString(k.Market) && nonce.MatchString(k.Nonce) && validDate(k.Day) && validDate(k.Next) && k.Next > k.Day && positive(k.Version)
}
func (r Receipt) Confirms(k Key) bool {
	return r.matches(k) && (k.Action != "publish" && k.Action != "revise" || r.validCarry())
}

// Recorded allows reading pre-upgrade archives only. Never use it to
// acknowledge a command, even on receipt lookup after a timeout.
func (r Receipt) Recorded() bool {
	if r.Carry == "" && (r.Action == "revise" || r.Action == "publish" && r.Expected == "") {
		return r.matches(r.Key)
	}
	return r.Confirms(r.Key)
}

func (r Receipt) matches(k Key) bool {
	if r.Key != k || r.At.IsZero() || r.Code != "applied" || !validDate(r.ActiveDay) || (r.Fills != "0" && !positive(r.Fills)) || !positive(r.Generation) {
		return false
	}
	if !k.Valid() || !positive(r.ActiveVersion) {
		return false
	}
	switch k.Action {
	case "cutoff":
		return r.ActiveDay == k.Day && r.Evidence == "" && r.ActiveVersion == k.Following.Version
	case "roll":
		return r.ActiveDay == k.Next && r.Evidence == "" && r.ActiveVersion == k.Following.Version
	case "revise":
		_, ok := r.Settlement()
		return ok && r.ActiveDay >= k.Day && r.Applied == k.Previous+1 && r.Evidence == k.Expected && r.Available >= 0
	case "publish", "settle":
		bill, ok := r.Settlement()
		return ok && bill.Adjustment == 0 && r.ActiveDay >= k.Day
	}
	return false
}
func Connected(path string) bool {
	if path == "" {
		return false
	}
	c, e := net.DialTimeout("unix", path, 200*time.Millisecond)
	if e != nil {
		return false
	}
	c.Close()
	return true
}

// ResponseWindow keeps the longer archive calculation budget off both
// owner controls and read-only recovery lookups.
func (q Request) ResponseWindow() time.Duration {
	if q.Action == "settle" && !q.Lookup {
		return 20 * time.Second
	}
	return 8 * time.Second
}

func Send(ctx context.Context, path string, q Request) (out Receipt, err error) {
	if !q.Valid() || !strings.HasPrefix(path, "/") {
		return out, errors.New("invalid market intent")
	}
	ctx, cancel := context.WithTimeout(ctx, q.ResponseWindow())
	defer cancel()
	c, e := (&net.Dialer{}).DialContext(ctx, "unix", path)
	if e != nil {
		return out, e
	}
	defer c.Close()
	end, _ := ctx.Deadline()
	if e = c.SetDeadline(end); e != nil {
		return out, e
	}
	if e = json.NewEncoder(c).Encode(q); e != nil {
		return out, e
	}
	err = json.NewDecoder(io.LimitReader(c, 16384)).Decode(&out)
	return
}
