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

type Key struct{ Market, Day, Next, Version, Action, Nonce string }
type Request struct {
	Key
	Lookup bool
}
type Receipt struct {
	Key
	ActiveDay, Fills, Generation, Code, Evidence string
	At                                           time.Time
}

var (
	market = regexp.MustCompile("^[A-Z][A-Z0-9._-]{0,23}$")
	nonce  = regexp.MustCompile("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$")
	proof  = regexp.MustCompile("^first=[1-9][0-9]*[|]cutoff=([1-9][0-9]*)[|]segments=[12][|]lots=[1-9][0-9]*[|]fee_cents=[0-9]+[|]margin_cents=[0-9]+[|]mark_ticks=[0-9]+$")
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
	case "cutoff", "roll", "settle", "publish":
	default:
		return false
	}
	return market.MatchString(k.Market) && nonce.MatchString(k.Nonce) && validDate(k.Day) && validDate(k.Next) && k.Next > k.Day && positive(k.Version)
}
func (r Receipt) Confirms(k Key) bool {
	if r.Key != k || r.At.IsZero() || r.Code != "applied" || !validDate(r.ActiveDay) || !positive(r.Fills) || !positive(r.Generation) {
		return false
	}
	switch k.Action {
	case "cutoff":
		return r.ActiveDay == k.Day && r.Evidence == ""
	case "roll":
		return r.ActiveDay == k.Next && r.Evidence == ""
	case "publish", "settle":
		m := proof.FindStringSubmatch(r.Evidence)
		return r.ActiveDay >= k.Day && len(m) == 2 && m[1] == r.Generation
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
func Send(ctx context.Context, path string, q Request) (out Receipt, err error) {
	if !q.Valid() || !strings.HasPrefix(path, "/") {
		return out, errors.New("invalid market intent")
	}
	ctx, cancel := context.WithTimeout(ctx, 8*time.Second)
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
	err = json.NewDecoder(io.LimitReader(c, 4096)).Decode(&out)
	return
}
