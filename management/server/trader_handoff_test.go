package main

import (
	"crypto/sha256"
	"encoding/json"
	"maps"
	"testing"
)

// Exercise both transport damage and a coherent image with an invalid
// business receipt. Never consume either, even after a successful prefix.
func verifyInvalidHandoff(t *testing.T, f *fundFixture) {
	t.Helper()
	ctx := t.Context()
	var raw []byte
	if err := f.db.QueryRow(ctx, "SELECT payload FROM manager_trader_handoff").Scan(&raw); err != nil {
		t.Fatal(err)
	}
	replace := func(body []byte, sum [32]byte) {
		t.Helper()
		tag, err := f.db.Exec(ctx, "UPDATE manager_trader_handoff SET payload=$1,digest=$2", body, sum[:])
		if err != nil || tag.RowsAffected() != 1 {
			t.Fatalf("handoff not retained: %v", err)
		}
	}
	refuse := func() {
		t.Helper()
		candidate := newTraderDesk(accounts{f.db})
		if err := candidate.resume(ctx); err == nil {
			t.Fatal("accepted invalid handoff")
		}
	}
	replace(raw, [32]byte{})
	refuse()
	var snap deskJournal
	if json.Unmarshal(raw, &snap) != nil || len(snap.Events) < 3 {
		t.Fatal("missing event history")
	}
	if snap.Version != 9 || len(snap.Cuts) != 1 || snap.Cuts[0].Names == "" || snap.Cuts[0].Receipt == "" {
		t.Fatal("missing terminal proof")
	}
	for _, mutate := range []func(*deskJournal){
		func(s *deskJournal) { s.Cuts = nil },
		func(s *deskJournal) { s.Version = 1 },
		func(s *deskJournal) { s.Version = 2 },
		func(s *deskJournal) { s.Version = 3 },
		func(s *deskJournal) { s.Version = 4 },
		func(s *deskJournal) { s.Version = 5 },
		func(s *deskJournal) { s.Version = 6 },
		func(s *deskJournal) { s.Version = 7 },
		func(s *deskJournal) { s.Version = 8 },
		func(s *deskJournal) { s.Cuts = append(s.Cuts, s.Cuts[0]) },
		func(s *deskJournal) { s.Cuts[0].Currency = "OTHER" },
		func(s *deskJournal) { s.Cuts[0].Names += "other" },
		func(s *deskJournal) { s.Cuts[0].Receipt += "stale" },
	} {
		invalid := snap
		invalid.Cuts = append([]deskCut(nil), snap.Cuts...)
		mutate(&invalid)
		changed, err := json.Marshal(invalid)
		if err != nil {
			t.Fatal(err)
		}
		replace(changed, sha256.Sum256(changed))
		refuse()
	}
	short := snap
	short.Events = short.Events[:len(short.Events)-1]
	truncated, err := json.Marshal(short)
	if err != nil {
		t.Fatal(err)
	}
	replace(truncated, sha256.Sum256(truncated))
	refuse()
	snap.Events[len(snap.Events)-1].Expected = []byte("{}")
	changed, err := json.Marshal(snap)
	if err != nil {
		t.Fatal(err)
	}
	replace(changed, sha256.Sum256(changed))
	refuse()
	replace(raw, sha256.Sum256(raw))
}

func TestTraderIncompleteHandoff(t *testing.T) {
	d := newTraderDesk(accounts{})
	d.journal = &deskJournal{}
	d.receipts[[2]string{"T01", "unconfirmed"}] = &bookReceipt{}
	if d.seal(t.Context()) != errHandoff {
		t.Fatal("sealed unresolved receipt")
	}
}

// Replay against changed policy, routing, fees and allocation records. The
// historical result must depend only on the inputs that produced it.
func verifyFamilyRestart(t *testing.T, f *fundFixture, prior *traderDesk) {
	t.Helper()
	if err := prior.seal(t.Context()); err != nil {
		t.Fatal(err)
	}
	d := newTraderDesk(accounts{f.db})
	if err := d.resume(t.Context()); err != nil {
		t.Fatal(err)
	}
	defer func() {
		for _, b := range d.books {
			b.freeze()
		}
	}()
	if d.epoch != prior.epoch || len(d.orders) != len(prior.orders) || len(d.books) != len(prior.books) || len(d.receipts) != len(prior.receipts) || d.recorded != prior.recorded || !maps.Equal(d.assigned, prior.assigned) {
		t.Fatal("desk restart identity mismatch")
	}
	for k, old := range prior.books {
		b := d.books[k]
		if b == nil || b.ownerVersion != old.ownerVersion || b.check.working != old.check.working || !maps.Equal(b.opening, old.opening) || !maps.Equal(b.ids, old.ids) || !maps.Equal(b.scopes, old.scopes) || !maps.Equal(b.check.usage, old.check.usage) || !maps.Equal(b.check.remaining, old.check.remaining) || !maps.Equal(b.check.positions, old.check.positions) || b.check.sequence != old.check.sequence || b.check.family != old.check.family || b.used != old.used || b.partials != old.partials || !b.latest.Equal(old.latest) {
			t.Fatal("changed funds, positions or bindings", k)
		}
	}
	for k, original := range prior.receipts {
		r := d.receipts[k]
		if r == nil || r.digest != original.digest || string(r.body) != string(original.body) {
			t.Fatal("changed request identity", k)
		}
	}
}

func TestTraderOwnerCut(t *testing.T) {
	b := &traderBook{master: "M", ids: map[string]int{"M": 7}, used: 4, check: newFamilyCheck()}
	b.check.working, b.check.family, b.check.sequence = 9, 378, 3
	b.check.usage[[2]string{"A", "X"}] = quantityUsage{2, 4}
	b.check.usage[[2]string{"B", "Y"}] = quantityUsage{9, 9}
	valid := "end 7 4 1 3 378 9 11 13\n"
	for _, wrong := range []string{"end 7 4\n", "end 7 4 2 3 378 9 11 13\n", "end 7 4 1 3 378 12 11 13\n", "end 7 4 1 3 377 9 11 13\n", "end 7 4 1 3 378 9 11 11\n"} {
		if b.verifyCut(wrong) == nil || b.ownerVersion != 0 {
			t.Fatal(wrong)
		}
	}
	if b.verifyCut(valid) != nil || b.verifyCut(valid) == nil || b.ownerVersion != 1 {
		t.Fatal("replay advanced owner cut")
	}
}

// Lose the actual private C++ child, with an outstanding five-lot cancel.
// No transmission or synthetic cancellation is allowed while it is absent.
func verifyLostChildHandoff(t *testing.T, f *fundFixture, epoch string) {
	t.Helper()
	d := newTraderDesk(accounts{f.db})
	if err := d.resume(t.Context()); err != nil {
		t.Fatal(err)
	}
	if d.epoch != epoch || len(d.books) != 1 || len(d.orders) != 2 {
		t.Fatal("lost original desk")
	}
	o := d.orders[1]
	b := o.book
	if !o.pending || o.decision.Working != 5 || b.lastImage == "" {
		t.Fatal("missing pending order proof")
	}
	verifyDeskMarks(t, d, o)
	original := b.process
	if err := original.Kill(); err != nil {
		t.Fatal(err)
	}
	<-b.done
	if len(settlementPicture(b)) != 0 {
		t.Fatal("stopped core advertised as live")
	}
	if b.exitErr == nil || !o.view().Frozen {
		t.Fatal("exit was not observed")
	}
	if _, err := o.report("confirm", 0); err == nil || b.process != original || !o.pending {
		t.Fatal("continued without core")
	}
	if err := d.plan(&bookTicket{}, b.master, o.decision.Quote.Currency, b.digits, b.opening, []familyOrder{o.order}, []familyDecision{o.decision}); err == nil {
		t.Fatal("admitted against lost owner")
	}
	if _, err := d.checkpoints(nil); err == nil {
		t.Fatal("accepted dead replacement during resume")
	}
	// Keep the aggregate scopes and balance unchanged. None of these
	// substitutions can be detected by checking net and overnight lots.
	if len(b.check.inventory) == 0 || b.check.inventory[0].lots == 0 {
		t.Fatal("missing remaining fill")
	}
	originalLot := b.check.inventory[0]
	for _, mutate := range []func(*fillParcel){
		func(p *fillParcel) { p.margin++ },
		func(p *fillParcel) { p.value++ },
		func(p *fillParcel) { p.key.version++ },
		func(p *fillParcel) { p.key.short = !p.key.short },
		func(p *fillParcel) { p.token = "2" },
		func(p *fillParcel) { p.token = "0" },
		func(p *fillParcel) { p.key.multiplier++ },
	} {
		mutate(&b.check.inventory[0])
		if _, err := d.checkpoints(map[*traderBook]bool{}); err == nil {
			t.Fatal("accepted a mismatched remaining fill")
		}
		b.check.inventory[0] = originalLot
	}
	proof := b.lastImage
	for _, bad := range []string{"", proof[:len(proof)-1], proof + "extra"} {
		b.lastImage = bad
		if _, err := d.checkpoints(map[*traderBook]bool{}); err == nil {
			t.Fatal("accepted incomplete owner image")
		}
	}
	b.lastImage = proof
	b.ownerVersion++
	if _, err := d.checkpoints(map[*traderBook]bool{}); err == nil {
		t.Fatal("accepted old image")
	}
	b.ownerVersion--
	if err := d.seal(t.Context()); err != nil {
		t.Fatal(err)
	}
	if d.seal(t.Context()) == nil {
		t.Fatal("published dead owner twice")
	}
	t.Log("reconciled the final verified child receipt with a pending five-lot hold")
}
