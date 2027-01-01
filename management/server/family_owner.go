package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

var familySlots = make(chan struct{}, 2)
var errFamilyReceipt = errors.New("invalid isolated admission receipt")

// Intern strings including account IDs (leading zeroes are significant).
// The child only accepts numeric records on stdin and has no trading channel.
func familyInput(ids map[string]int, orders []familyOrder, rows []familyDecision) (string, int) {
	id := func(s string) int {
		if ids[s] == 0 {
			ids[s] = len(ids) + 1
		}
		return ids[s]
	}
	var input strings.Builder
	n := 0
	for _, r := range rows {
		if r.Reason == "" {
			n++
		}
	}
	for i, r := range rows {
		if r.Reason != "" {
			continue
		}
		q := orders[i]
		if input.Len() == 0 {
			fmt.Fprintln(&input, id(r.Master), r.total, n)
		}
		sell, cancel := 0, 0
		if q.Direction == "sell" {
			sell = 1
		}
		if q.Cancel {
			cancel = 1
		}
		closing := 0
		if q.closing() {
			closing = 1
		}
		var caps [3]int64
		if r.Caps != nil {
			var err error
			caps, err = r.Caps.numbers()
			if err != nil {
				caps[0] = -1
			}
		}
		fmt.Fprintln(&input, q.Batch, i+1, id(q.Account), id(q.Trader), id(r.Quote.Market), id(q.Contract), id(r.Counter), r.CounterVersion, r.Grant, r.Revision, r.FundVersion, sell, q.Lots, q.Filled, cancel, r.ticks, r.available, r.margin, r.fee, r.filledMargin, r.filledFee, closing, q.purposeCode(), r.Quote.Multiplier, q.unitValue(r), caps[0], caps[1], caps[2], q.overnightCode())
	}
	return input.String(), n
}
func runFamily(ctx context.Context, orders []familyOrder, rows []familyDecision) error {
	input, n := familyInput(map[string]int{}, orders, rows)
	if n == 0 {
		return nil
	}
	bin := os.Getenv("MANAGER_MARKET_SOURCE")
	if !filepath.IsAbs(bin) {
		return errFamilyReceipt
	}
	select {
	case familySlots <- struct{}{}:
		defer func() { <-familySlots }()
	default:
		return errFamilyReceipt
	}
	ctx, cancel := context.WithTimeout(ctx, 3*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, bin, "--family-admission-v6")
	cmd.Env = []string{"LC_ALL=C"}
	cmd.Stdin = strings.NewReader(input)
	b, err := cmd.Output()
	if err != nil {
		return err
	}
	return verifyFamily(orders, rows, strings.NewReader(string(b)))
}

// Reconcile the whole cut before returning any token. No balance is posted.
func verifyFamily(orders []familyOrder, rows []familyDecision, out io.Reader) error {
	return newFamilyCheck().verify(orders, rows, out)
}

// Independent verifier only. The private C++ owner alone admits orders.
type familyCheck struct {
	usage                     map[[2]string]quantityUsage
	inventory                 dayInventory
	remaining                 map[string]int64
	positions                 map[[2]string]int64
	family, sequence, working int64
}

func newFamilyCheck() *familyCheck {
	return &familyCheck{usage: map[[2]string]quantityUsage{}, remaining: map[string]int64{}, positions: map[[2]string]int64{}}
}
func (v *familyCheck) verify(orders []familyOrder, rows []familyDecision, out io.Reader) error {
	remaining, positions := v.remaining, v.positions
	family, sequence := v.family, v.sequence
	for start, end := 0, 0; start < len(rows); start = end {
		for end < len(rows) && orders[end].Batch == orders[start].Batch {
			end++
		}
		reports := map[int][2]int64{}
		balances := map[int][2]int64{}
		for i := start; i < end; i++ {
			r := &rows[i]
			if r.Reason != "" {
				continue
			}
			if len(remaining) == 0 {
				family = r.total
			}
			if _, ok := remaining[r.Account]; !ok {
				remaining[r.Account] = r.available
			}
			var got [3]int64
			var before quantityUsage
			var status, token, a, f, released, gain int64
			var batch, row int
			var grant string
			var rev, counter, version int64
			if _, err := fmt.Fscan(out, &batch, &row, &grant, &rev, &counter, &version, &status, &token, &a, &f, &r.Executed, &r.Cancelled, &r.Working, &r.Position, &released, &gain, &got[0], &got[1], &got[2], &before.Gross, &before.Day); err != nil || batch != orders[i].Batch || row != i+1 || grant != r.Grant || rev != r.Revision || counter != r.CounterVersion || version != r.FundVersion {
				return errFamilyReceipt
			}
			key := [2]string{r.Account, orders[i].Contract}
			usage := v.usage[key]
			var caps [3]int64
			if r.Caps != nil {
				var e error
				caps, e = r.Caps.numbers()
				if e != nil {
					return errFamilyReceipt
				}
				r.Before = &before
			}
			if got != caps || before != usage {
				return errFamilyReceipt
			}
			r.ownerStatus = status
			limit, reason := usage.check(caps, orders[i])
			reports[i] = [2]int64{released, gain}
			amount := r.margin + r.fee
			switch {
			case limit != 0:
				if status != limit || token != 0 {
					return errFamilyReceipt
				}
				r.Reason = reason
			case amount > 0 && remaining[r.Account] < amount:
				if status != 1 || token != 0 {
					return errFamilyReceipt
				}
				r.Reason = "本户可用额度不足"
			case amount > 0 && family < amount:
				if status != 2 || token != 0 {
					return errFamilyReceipt
				}
				r.Reason = "主子账户合计可用额度不足"
			case !v.claim(orders[i], r, sequence+1):
				if status != 3 || token != 0 {
					return errFamilyReceipt
				}
				r.Reason = "同柜台、用途及方向的可平今仓不足"
			default:
				sequence++
				if status != 0 || token != sequence {
					return errFamilyReceipt
				}
				r.Token = strconv.FormatInt(token, 10)
				if !orders[i].closing() {
					usage.Gross += int64(orders[i].Lots)
					usage.Day += int64(orders[i].Lots)
					v.usage[key] = usage
				}
				remaining[r.Account] -= amount
				family -= amount
			}
			q := orders[i]
			var executed, cancelled, working int
			if token != 0 {
				executed = q.Filled
				working = q.Lots - executed
				if q.Cancel {
					cancelled = working
					working = 0
				}
				delta := int64(executed)
				if q.Direction == "sell" {
					delta = -delta
				}
				positions[[2]string{q.Account, q.Contract}] += delta
			}
			if r.Executed != executed || r.Cancelled != cancelled || r.Working != working {
				return errFamilyReceipt
			}
			v.working += int64(working)
			balances[i] = [2]int64{a, f}
		}
		for i := start; i < end; i++ {
			r, q := &rows[i], orders[i]
			if r.Token == "" {
				if reports[i] != [2]int64{} {
					return errFamilyReceipt
				}
				continue
			}
			if v.releaseQuantity(q, r.Executed, r.Cancelled) != nil {
				return errFamilyReceipt
			}
			release, pnl, err := v.inventory.settle(q, r, 0, 0, q.Cancel)
			if err != nil || reports[i] != [2]int64{release, pnl} {
				return errFamilyReceipt
			}
			refund := int64(0)
			if q.Cancel {
				refund = r.margin + r.fee - r.filledMargin - r.filledFee
			}
			var ok bool
			if remaining[r.Account], ok = checkedCash(remaining[r.Account], release, pnl, refund); !ok {
				return errFamilyReceipt
			}
			if family, ok = checkedCash(family, release, pnl, refund); !ok {
				return errFamilyReceipt
			}
		}
		for i := range balances {
			r := &rows[i]
			a, f := balances[i][0], balances[i][1]
			if a != remaining[r.Account] || f != family || r.Position != positions[[2]string{r.Account, orders[i].Contract}] {
				return errFamilyReceipt
			}
			r.Remaining = minorDisplay(a, r.Quote.Digits)
			r.FamilyRemaining = minorDisplay(f, r.Quote.Digits)
		}
	}
	var extra string
	if _, err := fmt.Fscan(out, &extra); err != io.EOF {
		return errFamilyReceipt
	}
	v.family, v.sequence = family, sequence
	return nil
}

// purposeCode is shared by order admission and signal checkpoint proofs.
// An unknown purpose must fail the core range check, never become speculation.
func (q familyOrder) purposeCode() int {
	switch q.Purpose {
	case "speculation":
		return 0
	case "hedge":
		return 1
	case "arbitrage":
		return 2
	default:
		return 3
	}
}

// A reservation flag, never a grant to transfer funds across a day boundary.
func (q familyOrder) overnightCode() int {
	if q.Overnight {
		return 1
	}
	return 0
}
