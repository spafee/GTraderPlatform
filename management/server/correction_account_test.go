package main

import (
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func correctionFill(seq, account string) observation {
	return observation{
		"kind": "fill", "sequence": seq, "day": "20261224", "generation": "7",
		"book": "301", "venue": "7", "venue_session": "107", "execution": "15",
		"account": account, "instrument": "100", "order": "949", "revision": "1",
		"reservation": "8", "intent": "9", "side": "buy", "order_lots": "2",
		"limit_ticks": "100", "quote_sequence": "4", "source_sequence": seq,
		"event": seq, "lots": "2", "price_ticks": "100",
	}
}

func TestCorrectionAccountAmbiguousWithinWindow(t *testing.T) {
	for _, seq := range []string{"4", "6"} {
		for _, change := range []string{"reverse", "replace"} {
			t.Run(change+"/"+seq, func(t *testing.T) {
				c := correctionObservation(change)
				w := eventWindow{Cut: 7, Issues: map[string]int{}, Rows: []observation{
					correctionFill("3", "11"), c, correctionFill(seq, "12"),
				}}
				if err := w.check(); err != nil || c["resolved_account"] != nil || w.Issues["重复业务标识或内容冲突"] != 1 {
					t.Fatalf("ambiguous correction: %v, %v, %v", c, w.Issues, err)
				}
			})
		}
	}
}

func TestCorrectionAccountAfterRotation(t *testing.T) {
	ctx, db := t.Context(), testDB(t)
	dir := t.TempDir()
	t.Setenv("MANAGER_OBSERVATION_RUN", "corrections")
	t.Setenv("MANAGER_OBSERVATION_DIR", dir)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	project := func(cut string, rows ...observation) error {
		t.Helper()
		status, err := json.Marshal(simulatedStatus("20261224", cut))
		if err != nil {
			t.Fatal(err)
		}
		if err = os.WriteFile(filepath.Join(dir, "status.json"), status, 0600); err != nil {
			t.Fatal(err)
		}
		var events []byte
		for _, row := range rows {
			row["schema"], row["source"], row["version"], row["tenant"], row["partition"] = 2, "offline", "11", "1", "99"
			line, err := json.Marshal(row)
			if err != nil {
				t.Fatal(err)
			}
			events = append(append(events, line...), '\n')
		}
		if err = os.WriteFile(filepath.Join(dir, "events-0.jsonl"), events, 0600); err != nil {
			t.Fatal(err)
		}
		return projectWindow(ctx, db, true)
	}
	get := func(query string, want int) []observation {
		t.Helper()
		reply := c.call("GET", "monitor/events?"+query, "", 200)
		var page struct{ Items []observation }
		if err := json.Unmarshal(reply.Body.Bytes(), &page); err != nil || len(page.Items) != want {
			t.Fatalf("%s: %s (%v)", query, reply.Body, err)
		}
		return page.Items
	}
	// An equal execution number in a different venue session or run is unrelated.
	other := correctionFill("2", "12")
	other["venue_session"] = "108"
	if err := project("6", other, correctionFill("3", "11"), correctionObservation("replace")); err != nil {
		t.Fatal(err)
	}
	if _, err := db.Exec(ctx, `INSERT INTO manager_v2_events SELECT 'other',seq,day,account,kind,body FROM manager_v2_events WHERE run='corrections' AND seq=3`); err != nil {
		t.Fatal(err)
	}
	const filter = "kind=correction&account=11"
	if got := get(filter, 1)[0].text("resolved_account"); got != "11" {
		t.Fatal(got)
	}

	// A duplicate arrives after both the original fill and correction rotated out.
	if err := project("8", correctionFill("7", "12")); err != nil {
		t.Fatal(err)
	}
	get(filter, 0)
	get("kind=correction&account=12", 0)
	get("kind=fill&account=11", 1)
	r := get("kind=correction&before=7", 1)[0]
	if r["resolved_account"] != nil || r.text("account") != "11" || r.text("sequence") != "5" {
		t.Fatal(r)
	}
	// Losing the derived account must not allow a change to the original report.
	bad := correctionObservation("replace")
	bad["account"] = "12"
	if err := project("9", bad); !errors.Is(err, errObservation) {
		t.Fatalf("changed report accepted: %v", err)
	}
	if err := project("9", correctionObservation("replace")); err != nil {
		t.Fatal(err)
	}
	get(filter, 0)
	if r := get("kind=correction", 1)[0]; r["resolved_account"] != nil || r.text("account") != "11" {
		t.Fatal(r)
	}
}
