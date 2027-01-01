package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"slices"

	"github.com/jackc/pgx/v5"
)

// Only private simulation commands are retained. No login proof, session,
// operator credential, production command or outbound route is recorded.
type deskJournal struct {
	Version    int
	Day, Epoch string
	Events     []deskEvent
	Cuts       []deskCut
}
type deskEvent struct {
	Settlement              *deskSettlement `json:",omitempty"`
	Trader, Request, Action string
	Row, Filled             int
	Orders                  []familyOrder
	Inputs                  []deskInput
	Opening                 map[string]deskBase
	Changes                 []deskChange
	Expected                []byte
}
type deskInput struct {
	Decision                                                      familyDecision
	Snapshot                                                      rateSnapshot
	Available, Total, Ticks, Margin, Fee, FilledMargin, FilledFee int64
}
type deskBase struct{ Version, Ledger, Cash, Allocated int64 }
type deskChange struct {
	ID            string
	Before, After deskBase
	Remaining     int64
}

func (v bookBase) saveBase() deskBase { return deskBase{v.version, v.ledger, v.cash, v.allocated} }
func (v deskBase) loadBase() bookBase { return bookBase{v.Version, v.Ledger, v.Cash, v.Allocated} }

func captureAdmission(t bookTicket, orders []familyOrder, rows []familyDecision) deskEvent {
	e := deskEvent{Trader: t.key[0], Request: t.key[1], Orders: orders}
	for _, r := range rows {
		e.Inputs = append(e.Inputs, deskInput{r, r.snapshot, r.available, r.total, r.ticks, r.margin, r.fee, r.filledMargin, r.filledFee})
	}
	if t.book != nil && t.book.ownerVersion == 0 {
		e.Opening = map[string]deskBase{}
		for id, v := range t.book.opening {
			e.Opening[id] = v.saveBase()
		}
	}
	for _, u := range t.updates {
		e.Changes = append(e.Changes, deskChange{u.id, u.before.saveBase(), u.after.saveBase(), u.remaining})
	}
	return e
}

var errHandoff = errors.New("simulation handoff incomplete or mismatched; preserve original holds")

// Called only after HTTP shutdown has drained all handlers. Uncertain
// ownership or any incomplete outcome forbids publishing a restart image.
func (d *traderDesk) seal(ctx context.Context) error {
	if d.journal == nil || !d.mu.TryLock() {
		return errHandoff
	}
	defer d.mu.Unlock()
	for _, r := range d.receipts {
		if len(r.body) == 0 {
			return errHandoff
		}
	}
	if d.sealed || d.journal.Version != 9 {
		return errHandoff
	}
	d.sealed = true
	exited := map[*traderBook]bool{}
	cuts, err := d.checkpoints(exited)
	if err != nil {
		return err
	}
	d.journal.Cuts = cuts
	// No further requests can enter. End all private owners before making
	// the handoff visible to a replacement process.
	for _, b := range d.books {
		if exited[b] {
			_ = b.writer.Close()
			_ = b.output.Close()
			continue
		}
		if err := b.writer.Close(); err != nil {
			return errHandoff
		}
		select {
		case <-b.done:
		case <-ctx.Done():
			return ctx.Err()
		}
		_ = b.output.Close()
		if b.exitErr != nil {
			return errHandoff
		}
	}
	raw, err := json.Marshal(d.journal)
	if err != nil || len(raw) > 64<<20 {
		return errHandoff
	}
	digest := sha256.Sum256(raw)
	tag, err := d.db.Exec(ctx, `INSERT INTO manager_trader_handoff(epoch,payload,digest,event_count,row_count,order_count)
 SELECT epoch,$2,$3,$5,$6,$7 FROM manager_trader_desks WHERE epoch=$1 AND day=$4::date`, d.epoch, raw, digest[:], tradeDay, len(d.journal.Events), d.recorded, len(d.orders))
	if err != nil {
		return fmt.Errorf("seal private desk: %w", err)
	}
	if tag.RowsAffected() != 1 && len(d.journal.Events) > 0 {
		return errHandoff
	}
	if len(exited) > 0 {
		log.Printf("offline trader handoff stored after %d private owner exits; replay and checkpoint verification still required", len(exited))
	}
	return nil
}

// A single cold transaction owns the image until the isolated C++ replay,
// receipt comparison and session retirement all succeed. Failure rolls back.
func (d *traderDesk) resume(ctx context.Context) error {
	d.journal = &deskJournal{Version: 9, Day: tradeDay, Epoch: d.epoch}
	err := pgx.BeginFunc(ctx, d.db, func(tx pgx.Tx) error {
		var epoch string
		var raw, expected []byte
		var events, rows, orders int
		err := tx.QueryRow(ctx, `SELECT h.epoch,h.payload,h.digest,h.event_count,h.row_count,h.order_count FROM manager_trader_handoff h
 JOIN manager_trader_desks k USING(epoch) WHERE k.day=$1::date FOR UPDATE OF h`, tradeDay).Scan(&epoch, &raw, &expected, &events, &rows, &orders)
		if errors.Is(err, pgx.ErrNoRows) {
			return nil
		}
		if err != nil {
			return err
		}
		// A legacy database may contain several dates. Do not consume even
		// a valid image if the funding lineage is ambiguous.
		if err = verifyTraderBinding(ctx, tx, tradeDay, epoch); err != nil {
			return err
		}
		sum := sha256.Sum256(raw)
		if !bytes.Equal(sum[:], expected) {
			return errHandoff
		}
		var snap deskJournal
		if json.Unmarshal(raw, &snap) != nil || snap.Day != tradeDay || snap.Epoch != epoch || snap.Version != 9 || snap.Cuts == nil || len(snap.Cuts) > deskBooks || len(snap.Events) != events || events > deskEvents {
			return errHandoff
		}
		d.epoch = epoch
		for i, e := range snap.Events {
			if ctx.Err() != nil {
				return ctx.Err()
			}
			if err = d.restoreEvent(e); err != nil {
				return fmt.Errorf("simulation event %d: %w", i+1, errHandoff)
			}
		}
		if d.recorded != rows || len(d.orders) != orders {
			return errHandoff
		}
		cuts, err := d.checkpoints(nil)
		if err != nil || !slices.Equal(cuts, snap.Cuts) {
			return errHandoff
		}
		for _, b := range d.books {
			select {
			case <-b.done:
				return errHandoff
			default:
			}
		}
		if _, err = tx.Exec(ctx, "UPDATE manager_trader_sessions SET expires_at=least(expires_at,clock_timestamp()) WHERE epoch=$1", epoch); err != nil {
			return err
		}
		tag, err := tx.Exec(ctx, "DELETE FROM manager_trader_handoff WHERE epoch=$1", epoch)
		if err != nil || tag.RowsAffected() != 1 {
			return errHandoff
		}
		d.journal = &snap
		d.publishFunds()
		return nil
	})
	if err != nil {
		for _, b := range d.books {
			b.freeze()
		}
	}
	return err
}

func (d *traderDesk) restoreEvent(e deskEvent) error {
	if e.Settlement != nil {
		if e.Action != "" || e.Trader != "" || e.Request != "" || e.Row != 0 || e.Filled != 0 || len(e.Orders)+len(e.Inputs)+len(e.Opening)+len(e.Changes) != 0 || len(e.Expected) == 0 {
			return errHandoff
		}
		digest, repeat, err := d.applySettlement(*e.Settlement, true)
		if err != nil || repeat || !bytes.Equal(e.Expected, []byte(digest)) {
			return errHandoff
		}
		return nil
	}
	if !bindingCode.MatchString(e.Trader) || !bindingCode.MatchString(e.Request) || len(e.Expected) == 0 {
		return errHandoff
	}
	if e.Action != "" {
		if e.Action != "cancel" && e.Action != "confirm" && e.Action != "fill" {
			return errHandoff
		}
		for _, o := range d.orders {
			if o.order.Trader != e.Trader || o.request != e.Request || o.row != e.Row {
				continue
			}
			repeat, err := o.report(e.Action, e.Filled)
			if err != nil || repeat {
				return errHandoff
			}
			d.captureOrder(o)
			got, err := json.Marshal(o.view())
			if err != nil || !bytes.Equal(got, e.Expected) {
				return errHandoff
			}
			return nil
		}
		return errHandoff
	}
	n := len(e.Orders)
	if n == 0 || n > 64 || n != len(e.Inputs) || d.recorded+n > deskRows {
		return errHandoff
	}
	t := d.ticket(e.Orders, e.Request)
	if t.prior != nil {
		return errHandoff
	}
	rows := make([]familyDecision, n)
	var master, currency string
	digits := -1
	for i, v := range e.Inputs {
		q := e.Orders[i]
		r := v.Decision
		if !q.validMarketReplay() || q.Trader != e.Trader || q.Day != tradeDay || q.Account != r.Account || q.Batch != r.Batch || q.Strategy != r.Strategy {
			return errHandoff
		}
		if r.Reason == "" {
			if r.Master == "" || r.Quote.Currency == "" || master != "" && (r.Master != master || r.Quote.Currency != currency) {
				return errHandoff
			}
			master, currency, digits = r.Master, r.Quote.Currency, r.Quote.Digits
			r.snapshot = v.Snapshot
			r.available, r.total, r.ticks = v.Available, v.Total, v.Ticks
			r.margin, r.fee, r.filledMargin, r.filledFee = v.Margin, v.Fee, v.FilledMargin, v.FilledFee
		}
		rows[i] = r
	}
	if master != "" {
		members := bookBases{}
		if b := d.books[[2]string{master, currency}]; b != nil {
			if len(e.Opening) != 0 {
				return errHandoff
			}
			members = b.opening
		} else {
			if len(e.Opening) == 0 {
				return errHandoff
			}
			for id, v := range e.Opening {
				members[id] = v.loadBase()
			}
		}
		if err := d.plan(&t, master, currency, digits, members, e.Orders, rows); err != nil {
			return err
		}
		for _, u := range e.Changes {
			prior, ok := members[u.ID]
			if !ok || prior != u.Before.loadBase() {
				return errHandoff
			}
			t.updates = append(t.updates, allocationChange{u.ID, prior, u.After.loadBase(), u.Remaining})
		}
	}
	body, err := d.execute(t, e.Orders, rows)
	if err != nil || !bytes.Equal(body, e.Expected) {
		return errHandoff
	}
	return nil
}
