package main

import (
	"encoding/json"
	"maps"
	"os"
	"strings"
	"testing"
)

func TestActualEventWindow(t *testing.T) {
	dir := os.Getenv("MANAGER_TEST_OBSERVATIONS")
	if dir == "" {
		t.Skip("provide isolated continuous_sim directory")
	}
	t.Setenv("MANAGER_OBSERVATION_RUN", "sim1")
	t.Setenv("MANAGER_OBSERVATION_DIR", dir)
	w, err := collectWindow(t.Context(), dir)
	if err != nil {
		t.Fatal(err)
	}
	t.Log(len(w.Rows), w.Issues)
	db := testDB(t)
	for range 2 {
		if err := projectEvents(t.Context(), db); err != nil {
			t.Fatal(err)
		}
	}
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	r := c.call("GET", "monitor/events?kind=fill", "", 200)
	var result struct {
		Items []observation
		More  bool
	}
	if err := json.Unmarshal(r.Body.Bytes(), &result); err != nil || len(result.Items) == 0 || result.Items[0].text("kind") != "fill" {
		t.Fatal(err, r.Body.String()[:min(140, r.Body.Len())])
	}
	t.Log(result.Items[0])
	if os.Getenv("MANAGER_INSPECT_BINARY") != "" {
		for range 2 {
			if err = inspectRun(t.Context(), db); err != nil {
				t.Fatal(err)
			}
		}
		var matches, missing, mismatch int
		if err = db.QueryRow(t.Context(), "SELECT count(*) filter(where comparison='matched'),count(*) filter(where comparison='missing'),count(*) filter(where comparison='mismatch') FROM manager_v2_proofs").Scan(&matches, &missing, &mismatch); err != nil || matches == 0 || missing+mismatch != 0 {
			t.Fatal(err, matches, missing, mismatch)
		}
		t.Log("matched", matches)
		var accounts int
		if err = db.QueryRow(t.Context(), "SELECT count(*) FROM manager_v2_proofs WHERE kind='capital' AND comparison='matched'").Scan(&accounts); err != nil || accounts != 8 {
			t.Fatal("risk, OMS, fills and receipt", accounts, err)
		}
		if err = db.QueryRow(t.Context(), "SELECT count(*) FROM manager_v2_proofs WHERE kind='fifo' AND comparison='matched'").Scan(&accounts); err != nil || accounts != 16 {
			t.Fatal("position vs effective lots", accounts, err)
		}
		raw := c.call("GET", "monitor/evidence?kind=fill&account=10", "", 200)
		var snapshot struct {
			Summary map[string]string
			Cut     string
			Total   int
			Items   []observation
		}
		if err = json.Unmarshal(raw.Body.Bytes(), &snapshot); err != nil || snapshot.Total == 0 || snapshot.Cut == "" {
			t.Fatal(err, snapshot.Total)
		}
		if s := snapshot.Summary; s["basis"] != "segment_projection" || s["segments"] != "4" ||
			s["orders"] != "320" || s["fills"] != "428" || s["confirmed"] != "4" ||
			s["unknown"] != "0" || s["conflicts"] != "0" || s["frozen_lots"] != "0" || s["unsettled_lots"] != "0" {
			t.Fatal("full-run summary changed by account and fill filters", s)
		}
		for _, r := range snapshot.Items {
			if r.text("account") != "10" || r.text("kind") != "fill" || r.text("comparison") != "matched" {
				t.Fatal(r)
			}
		}
		c.call("GET", "monitor/evidence?export=1&cut=bad", "", 409)
		csv := c.call("GET", "monitor/evidence?kind=fill&account=10&export=1&cut="+snapshot.Cut, "", 200)
		if strings.Count(csv.Body.String(), "\n") != snapshot.Total+1 {
			t.Fatal("export count")
		}
		c.call("GET", "monitor/evidence?before=4&cut="+snapshot.Cut, "", 200)
	}
	c.call("GET", "monitor/events?cut=1", "", 409)
}

func TestEventGuard(t *testing.T) {
	_, user := accessFixture(t)
	signInOperator(&user, accessPassword)
	for _, path := range []string{"monitor/events", "monitor/evidence", "monitor/evidence?export=1"} {
		user.call("GET", path, "", 403)
	}
}
func TestEventWindowProblems(t *testing.T) {
	w := eventWindow{Cut: 8, Issues: map[string]int{}, Rows: []observation{
		{"kind": "correction", "sequence": "3", "prior": "1", "execution": "88"},
		{"kind": "funds", "sequence": "1"}, {"kind": "funds", "sequence": "1"},
	}}
	if w.check() != nil || len(w.Rows) != 2 || w.Issues["更正目标或前序不符"] != 1 || w.Issues["重复序号"] != 1 || w.Issues["尾部观测缺口"] != 1 {
		t.Fatal(w)
	}
	w.Rows = append(w.Rows, observation{"kind": "position", "sequence": "1"})
	if w.check() == nil {
		t.Fatal("conflict accepted")
	}
}

func correctionObservation(change string) observation {
	r := observation{"kind": "correction", "sequence": "5", "day": "20261224", "generation": "7",
		"book": "301", "venue": "7", "venue_session": "107", "execution": "15",
		"producer": "1015", "epoch": "43", "source_sequence": "2", "correction": "2",
		"prior": "0", "revision": "1", "change": change}
	if change == "replace" {
		r["account"], r["instrument"], r["order"], r["lots"], r["price_ticks"] = "11", "100", "949", "2", "99"
	}
	return r
}

func TestCorrectionScope(t *testing.T) {
	for _, change := range []string{"replace", "reverse"} {
		for _, tc := range []struct {
			name, day, generation, book, revision, account string
			issues                                         int
		}{
			{"late", "20261224", "7", "301", "1", "11", 0},
			{"wrong-day", "20261225", "7", "301", "1", "", 1},
			{"wrong-generation", "20261224", "8", "301", "1", "", 1},
			{"wrong-book", "20261224", "7", "300", "1", "", 1},
			{"skipped-revision", "20261224", "7", "301", "2", "", 1},
		} {
			t.Run(change+"/"+tc.name, func(t *testing.T) {
				// Order 949 belongs to yesterday's segment. Its correction arrives
				// after the first order of the new day, as in an overlapping run.
				r := correctionObservation(change)
				r["day"], r["generation"], r["book"], r["revision"] = tc.day, tc.generation, tc.book, tc.revision
				w := eventWindow{Cut: 6, Issues: map[string]int{}, Rows: []observation{
					{"kind": "binding", "sequence": "1", "account": "11", "book": "301", "venue": "7", "instrument": "100"},
					{"kind": "submit", "sequence": "2", "day": "20261224", "generation": "7", "account": "11", "book": "301", "venue": "7", "instrument": "100", "order": "949"},
					{"kind": "submit", "sequence": "3", "day": "20261225", "generation": "8", "account": "11", "book": "301", "venue": "7", "instrument": "100", "order": "950"},
					{"kind": "fill", "sequence": "4", "day": "20261224", "generation": "7", "account": "11", "book": "301", "venue": "7", "instrument": "100", "order": "949", "venue_session": "107", "execution": "15"},
					r,
				}}
				if err := w.check(); err != nil || r.text("resolved_account") != tc.account || w.Issues["更正目标或前序不符"] != tc.issues {
					t.Errorf("observation account=%q issues=%v err=%v", r.text("resolved_account"), w.Issues, err)
				}
			})
		}
	}
}

func TestCorrectionProofScope(t *testing.T) {
	db := testDB(t)
	fill := observation{"kind": "fill", "term": "1", "cut": "207", "day": "20261224", "generation": "7",
		"account": "11", "book": "301", "instrument": "100", "order": "949", "order_revision": "1",
		"venue": "7", "session": "107", "execution": "15", "event": "15", "source_sequence": "15",
		"lots": "2", "ticks": "100", "order_lots": "2", "limit_ticks": "100", "receipt": "unknown"}
	changed := func(row observation, key, value string) observation {
		modified := maps.Clone(row)
		modified[key] = value
		return modified
	}
	noBook := maps.Clone(fill)
	delete(noBook, "book")
	for _, change := range []string{"replace", "reverse"} {
		r := correctionObservation(change)
		f := observation{"kind": "effective", "term": "1", "cut": "207", "day": "20261224", "generation": "7",
			"account": "11", "instrument": "100", "order": "949", "venue": "7", "session": "107", "execution": "15",
			"producer": "1015", "epoch": "43", "source_sequence": "2", "correction": "2",
			"prior": "0", "change_revision": "1", "lots": "0", "receipt": "unknown",
			"original": "2", "original_ticks": "100", "side": "buy"}
		if change == "replace" {
			f["lots"], f["ticks"] = "2", "99"
		}
		for _, tc := range []struct {
			name      string
			event     observation
			originals []observation
			want      string
		}{
			{"late", r, []observation{fill}, "matched"},
			{"wrong-day", changed(r, "day", "20261225"), []observation{fill}, "mismatch"},
			{"wrong-generation", changed(r, "generation", "8"), []observation{fill}, "mismatch"},
			{"wrong-book", changed(r, "book", "300"), []observation{fill}, "mismatch"},
			{"other-source", changed(r, "producer", "1017"), []observation{fill}, "missing"},
			{"missing-fill", r, nil, "missing"},
			{"missing-book", r, []observation{noBook}, "missing"},
			{"conflicting-book", r, []observation{fill, changed(fill, "book", "300")}, "duplicate"},
			{"other-order", r, []observation{changed(fill, "order", "950")}, "mismatch"},
			{"other-account", r, []observation{changed(fill, "account", "10")}, "mismatch"},
			{"other-instrument", r, []observation{changed(fill, "instrument", "99")}, "mismatch"},
			{"other-day", r, []observation{changed(fill, "day", "20261225")}, "mismatch"},
			{"other-generation", r, []observation{changed(fill, "generation", "8")}, "mismatch"},
			{"other-cut", r, []observation{changed(fill, "cut", "208")}, "mismatch"},
			{"other-term", r, []observation{changed(fill, "term", "2")}, "mismatch"},
			{"other-session", r, []observation{changed(fill, "session", "110")}, "missing"},
		} {
			t.Run(change+"/"+tc.name, func(t *testing.T) {
				ctx := t.Context()
				tx, err := db.Begin(ctx)
				if err != nil {
					t.Fatal(err)
				}
				defer tx.Rollback(ctx)
				if _, err = tx.Exec(ctx, "CREATE TEMP TABLE checked(line bigint,body jsonb) ON COMMIT DROP"); err != nil {
					t.Fatal(err)
				}
				for i, body := range append([]observation{f}, tc.originals...) {
					if _, err = tx.Exec(ctx, "INSERT INTO checked VALUES ($1,$2)", i+1, body); err != nil {
						t.Fatal(err)
					}
				}
				// No observed fill is needed. Only the independent, sealed fill can prove the book.
				if _, err = tx.Exec(ctx, "INSERT INTO manager_v2_events VALUES ('a',5,$1::text::date,'11','correction',$2)", tc.event.text("day"), tc.event); err != nil {
					t.Fatal(err)
				}
				for _, sql := range []string{matchOrdersSQL, matchCorrectionsSQL} {
					if _, err = tx.Exec(ctx, sql, "a"); err != nil {
						t.Fatal(err)
					}
				}
				var comparison, receipt string
				if err = tx.QueryRow(ctx, "SELECT comparison,body->>'receipt' FROM manager_v2_proofs WHERE run='a' AND line=1").Scan(&comparison, &receipt); err != nil || comparison != tc.want || receipt != "unknown" {
					t.Errorf("comparison=%q want %q receipt=%q err=%v", comparison, tc.want, receipt, err)
				}
			})
		}
	}
}

// Totals alone cannot detect an equal-quantity substitution or a fork of
// the same correction. Check the first import before any prior snapshot exists.
func TestExecutionPair(t *testing.T) {
	ctx, db := t.Context(), testDB(t)
	const terminal = `UPDATE manager_v2_events SET body=body||'{"prior":"1","revision":"2"}' WHERE seq=5;
          UPDATE checked SET body=body||'{"prior":"1","change_revision":"2"}' WHERE line=4;`
	const chain = terminal + `
          INSERT INTO manager_v2_events SELECT run,4,day,account,kind,body||'{"sequence":"4","correction":"1","source_sequence":"1","prior":"0","revision":"1","price_ticks":"98"}' FROM manager_v2_events WHERE seq=5;`
	const reverse = chain + `UPDATE manager_v2_events SET body=(body-ARRAY['account','instrument','order','lots','price_ticks'])||'{"change":"reverse"}' WHERE seq=4;`
	const third = chain + `INSERT INTO manager_v2_events SELECT run,6,day,account,kind,
          body||'{"sequence":"6","correction":"3","source_sequence":"3","prior":"2","revision":"3"}' FROM manager_v2_events WHERE seq=5;
          UPDATE checked SET body=body||'{"prior":"2","change_revision":"3","correction":"3","source_sequence":"3"}' WHERE line=4;`
	// Execution 13 occupies the first slot on the same correction source.
	const shared = terminal + `
          INSERT INTO manager_v2_events SELECT run,2,day,account,kind,
          body||'{"sequence":"2","execution":"13","order":"945","prior":"0","revision":"1","source_sequence":"1","correction":"1"}' FROM manager_v2_events WHERE seq=5;
          UPDATE checked SET body=body||'{"correction":"1","prior":"0","change_revision":"1","producer":"1015","epoch":"43","source_sequence":"1","ticks":"99"}' WHERE line=2;`
	// Both executions first show revision 2. Observations 2 and 4 can
	// cover both predecessors, but the source has just one free number.
	const competing = terminal + `
          UPDATE manager_v2_events SET seq=6,body=body||'{"sequence":"6","source_sequence":"3"}' WHERE seq=5;
          INSERT INTO manager_v2_events SELECT run,5,day,account,kind,
          body||'{"sequence":"5","execution":"13","order":"945","source_sequence":"2","correction":"1"}' FROM manager_v2_events WHERE seq=6;
          UPDATE checked SET body=body||'{"correction":"1","prior":"1","change_revision":"2","producer":"1015","epoch":"43","source_sequence":"2","ticks":"99"}' WHERE line=2;
          UPDATE checked SET body=body||'{"source_sequence":"3"}' WHERE line=4;`
	const enough = competing + `
          UPDATE manager_v2_events SET body=body||'{"source_sequence":"4"}' WHERE seq=6;
          UPDATE checked SET body=body||'{"source_sequence":"4"}' WHERE line=4;`
	// A long unused prefix cannot host a revision after an observed predecessor.
	const bounded = competing + `
          UPDATE manager_v2_events SET seq=seq+3,body=body||jsonb_build_object('sequence',(seq+3)::text,'source_sequence',(seq+8)::text,'prior','2','revision','3') WHERE seq IN (5,6);
          UPDATE checked SET body=body||jsonb_build_object('source_sequence',(line/2+12)::text,'prior','2','change_revision','3') WHERE line IN (2,4);
          INSERT INTO manager_v2_events SELECT run,seq-4,day,account,kind,
          body||jsonb_build_object('sequence',(seq-4)::text,'source_sequence',(seq+2)::text,'prior','0','revision','1','correction',seq::text) FROM manager_v2_events WHERE seq IN (8,9);`
	for _, tc := range []struct{ name, mutate, want string }{
		{"original", "", "matched,independent,matched,matched"},
		{"sell", `UPDATE manager_v2_events SET body=body||'{"side":"sell"}' WHERE seq=1`, "mismatch,independent,matched,matched"},
		{"corrected-side", `UPDATE manager_v2_events SET body=body||'{"side":"sell"}' WHERE seq=3`, "matched,independent,mismatch,matched"},
		{"substitution", `UPDATE checked SET body=(SELECT body FROM checked WHERE line=4) WHERE line=2`, "missing,duplicate,duplicate,duplicate"},
		{"missing-original", `UPDATE checked SET body=body-'original' WHERE line=4`, "matched,independent,matched,missing"},
		{"wrong-original", `UPDATE checked SET body=body||'{"original":"199","original_ticks":"777"}' WHERE line=4`, "matched,independent,matched,mismatch"},
		{"uncorrected-price", `UPDATE checked SET body=body||'{"ticks":"77"}' WHERE line=2`, "matched,mismatch,matched,matched"},
		{"no-id", `UPDATE checked SET body=body-'correction' WHERE line=4`, "matched,independent,matched,mismatch"},
		{"no-terminal", `UPDATE checked SET body=(body-ARRAY['correction','prior','change_revision','producer','epoch','source_sequence'])||'{"ticks":"100"}' WHERE line=4`, "matched,independent,matched,mismatch"},
		{"fork", `INSERT INTO manager_v2_events SELECT run,6,day,account,kind,body||'{"correction":"3","source_sequence":"3"}' FROM manager_v2_events WHERE seq=5`, "matched,independent,matched,duplicate"},
		{"skipped-revision", `UPDATE manager_v2_events SET body=body||'{"revision":"2"}' WHERE seq=5;
          UPDATE checked SET body=body||'{"change_revision":"2"}' WHERE line=4`, "matched,independent,matched,mismatch"},
		{"stale-terminal", `INSERT INTO manager_v2_events SELECT run,6,day,account,kind,body||'{"correction":"3","source_sequence":"3","prior":"1","revision":"2"}' FROM manager_v2_events WHERE seq=5`, "matched,independent,matched,mismatch"},
		{"visible-terminal", terminal, "matched,independent,matched,matched"},
		{"before-original", `UPDATE manager_v2_events SET seq=2,body=body||'{"sequence":"2"}' WHERE seq=5`, "matched,independent,matched,mismatch"},
		{"no-room-after-fill", terminal + `UPDATE manager_v2_events SET seq=4,body=body||'{"sequence":"4"}' WHERE seq=5`, "matched,independent,matched,mismatch"},
		{"chain", chain, "matched,independent,matched,matched"},
		{"prior-producer", chain + `UPDATE manager_v2_events SET body=body||'{"producer":"1017"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-epoch", chain + `UPDATE manager_v2_events SET body=body||'{"epoch":"44"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-out-of-order", chain + `UPDATE manager_v2_events SET body=body||'{"source_sequence":"3"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"source-gap", chain + `UPDATE manager_v2_events SET body=body||'{"source_sequence":"10"}' WHERE seq=5;
          UPDATE checked SET body=body||'{"source_sequence":"10"}' WHERE line=4`, "matched,independent,matched,matched"},
		{"third", third, "matched,independent,matched,matched"},
		{"prior-conflicting-source", third + `UPDATE manager_v2_events SET body=body||'{"source_sequence":"1"}' WHERE seq=5`, "matched,independent,matched,duplicate"},
		{"prior-conflicting-id", third + `UPDATE manager_v2_events SET body=body||'{"correction":"1"}' WHERE seq=5`, "matched,independent,matched,duplicate"},
		{"first-visible-second", third + `DELETE FROM manager_v2_events WHERE seq=4`, "matched,independent,matched,matched"},
		{"first-visible-source-too-early", third + `DELETE FROM manager_v2_events WHERE seq=4;
          UPDATE manager_v2_events SET body=body||'{"source_sequence":"1"}' WHERE seq=5`, "matched,independent,matched,mismatch"},
		{"shared-source-no-slot", shared, "matched,matched,matched,mismatch"},
		{"shared-source-double-use", competing, "matched,mismatch,matched,mismatch"},
		{"shared-source-oversized-claim", competing + `
          UPDATE manager_v2_events SET seq=7,body=body||'{"sequence":"7","prior":"2","revision":"3"}' WHERE seq=6;
          UPDATE checked SET body=body||'{"prior":"2","change_revision":"3"}' WHERE line=4;`, "matched,mismatch,matched,mismatch"},
		{"shared-source-exact-room", enough, "matched,matched,matched,matched"},
		{"shared-source-other-epoch", competing + `UPDATE manager_v2_events SET body=body||'{"epoch":"44"}' WHERE seq=6;
          UPDATE checked SET body=body||'{"epoch":"44"}' WHERE line=4;`, "matched,matched,matched,matched"},
		{"shared-observation-double-use", enough + `UPDATE manager_v2_events SET seq=2 WHERE seq=1;`, "matched,mismatch,matched,mismatch"},
		{"shared-observation-oversized-claim", enough + `
          UPDATE manager_v2_events SET seq=2 WHERE seq=1;
          UPDATE manager_v2_events SET body=body||'{"source_sequence":"5","prior":"2","revision":"3"}' WHERE seq=6;
          UPDATE checked SET body=body||'{"source_sequence":"5","prior":"2","change_revision":"3"}' WHERE line=4;`, "matched,mismatch,matched,mismatch"},
		{"empty-observation-window", enough + `
          INSERT INTO manager_v2_events VALUES ('a',4,'2026-12-24','11','refusal','{"kind":"refusal","reason":"quote","sequence":"4"}');`, "matched,matched,matched,mismatch"},
		{"shared-source-after-prior", bounded, "matched,mismatch,matched,mismatch"},
		{"shared-source-after-prior-room", bounded + `UPDATE manager_v2_events SET body=body||'{"source_sequence":"15"}' WHERE seq=9;
          UPDATE checked SET body=body||'{"source_sequence":"15"}' WHERE line=4;`, "matched,matched,matched,matched"},
		{"shared-source-room", shared + `UPDATE manager_v2_events SET body=body||'{"source_sequence":"3"}' WHERE seq=5;
          UPDATE checked SET body=body||'{"source_sequence":"3"}' WHERE line=4`, "matched,matched,matched,matched"},
		{"separate-source", shared + `UPDATE manager_v2_events SET body=body||'{"epoch":"44"}' WHERE seq=2;
          UPDATE checked SET body=body||'{"epoch":"44"}' WHERE line=2`, "matched,matched,matched,matched"},
		{"prior-gap", third + `DELETE FROM manager_v2_events WHERE seq=5`, "matched,independent,matched,matched"},
		{"prior-occupied-gap", third + `UPDATE manager_v2_events SET kind='refusal',body='{"kind":"refusal","reason":"quote","sequence":"5"}' WHERE seq=5`, "matched,independent,matched,mismatch"},
		{"prior-impossible-gap", third + `DELETE FROM manager_v2_events WHERE seq=5;
          UPDATE manager_v2_events SET seq=5,body=body||'{"sequence":"5"}' WHERE seq=6`, "matched,independent,matched,mismatch"},
		{"prior-account", chain + `UPDATE manager_v2_events SET body=body||'{"account":"10"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-instrument", chain + `UPDATE manager_v2_events SET body=body||'{"instrument":"101"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-order", chain + `UPDATE manager_v2_events SET body=body||'{"order":"945"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-day", chain + `UPDATE manager_v2_events SET body=body||'{"day":"20261225"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-quantity", chain + `UPDATE manager_v2_events SET body=body||'{"lots":"0"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-source-zero", chain + `UPDATE manager_v2_events SET body=body||'{"source_sequence":"0"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-reverse-replacement", chain + `UPDATE manager_v2_events SET body=body||'{"change":"reverse"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-reverse", reverse, "matched,independent,matched,matched"},
		{"prior-book", reverse + `UPDATE manager_v2_events SET body=body||'{"book":"302"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
		{"prior-generation", reverse + `UPDATE manager_v2_events SET body=body||'{"generation":"8"}' WHERE seq=4`, "matched,independent,matched,mismatch"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			tx, err := db.Begin(ctx)
			if err != nil {
				t.Fatal(err)
			}
			defer tx.Rollback(ctx)
			_, err = tx.Exec(ctx, `CREATE TEMP TABLE checked(line bigint,body jsonb) ON COMMIT DROP;
 INSERT INTO checked SELECT i,'{"kind":"fill","term":"1","cut":"207","day":"20261224","generation":"7","account":"11","book":"301","instrument":"100","venue":"7","session":"107","lots":"2","ticks":"100","receipt":"unknown"}'::jsonb
   || jsonb_build_object('order',(943+2*i)::text,'event',i::text,'execution',(12+i)::text) FROM generate_series(1,3,2) i;
 INSERT INTO manager_v2_events SELECT 'a',line,'2026-12-24','11','fill',body||'{"venue_session":"107","side":"buy","price_ticks":"100"}' FROM checked;
 INSERT INTO checked SELECT line+1,(body-'book')||'{"kind":"effective","side":"buy","original":"2","original_ticks":"100"}'
   || CASE WHEN line=3 THEN '{"ticks":"99","correction":"2","prior":"0","change_revision":"1","producer":"1015","epoch":"43","source_sequence":"2"}'::jsonb ELSE '{}' END FROM checked;`)
			if err != nil {
				t.Fatal(err)
			}
			if _, err = tx.Exec(ctx, `INSERT INTO manager_v2_events VALUES('a',5,'2026-12-24','11','correction',$1)`, correctionObservation("replace")); err != nil {
				t.Fatal(err)
			}
			if tc.mutate != "" {
				if _, err = tx.Exec(ctx, tc.mutate); err != nil {
					t.Fatal(err)
				}
			}
			for _, sql := range []string{matchOrdersSQL, matchCorrectionsSQL} {
				if _, err = tx.Exec(ctx, sql, "a"); err != nil {
					t.Fatal(err)
				}
			}
			var got string
			if err = tx.QueryRow(ctx, `SELECT string_agg(comparison,',' ORDER BY line) FROM manager_v2_proofs WHERE run='a' AND (body->>'receipt'='unknown' OR line<0)`).Scan(&got); err != nil || got != tc.want {
				t.Fatalf("got %q want %q err=%v", got, tc.want, err)
			}
		})
	}
}

func TestEventFileIsolation(t *testing.T) {
	dir := t.TempDir()
	root, err := os.OpenRoot(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer root.Close()
	w := eventWindow{Cut: 5, Part: "99", Issues: map[string]int{}}
	const name = "events-0.jsonl"
	if readPage(t.Context(), root, name, &w) != nil || len(w.Issues) != 1 {
		t.Fatal(w)
	}
	for _, body := range []string{"{", "{}\n", "{\"kind\":\"fill\",\"kind\":\"position\"}\n"} {
		if err = os.WriteFile(dir+"/"+name, []byte(body), 0600); err != nil {
			t.Fatal(err)
		}
		err = readPage(t.Context(), root, name, &w)
		if (body == "{") != (err == nil) {
			t.Fatal(body, err)
		}
	}
	if w.Issues["末行未完成"] != 1 {
		t.Fatal(w)
	}
	if err = os.Symlink(name, dir+"/events-1.jsonl"); err != nil {
		t.Fatal(err)
	}
	if readPage(t.Context(), root, "events-1.jsonl", &w) == nil {
		t.Fatal("symlink followed")
	}
}

func TestEventComparisonIsolation(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	tx, err := db.Begin(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback(ctx)
	// All four discrepancies use a single management-only transaction. No
	// mutation of any retained simulator evidence, receipt or intent.
	_, err = tx.Exec(ctx, `CREATE TEMP TABLE checked(line bigint,body jsonb) ON COMMIT DROP;
 INSERT INTO checked SELECT i,jsonb_build_object('day','20261224','generation','7','account','10','order',i::text,'kind','fill','event',i::text,'lots','1','receipt','confirmed')
 FROM generate_series(1,4) i;
 INSERT INTO manager_v2_events SELECT 'a',line,'2026-12-24','10','fill',
 CASE WHEN line=2 THEN body||'{"lots":"9"}' ELSE body END FROM checked WHERE line>1;
 INSERT INTO manager_v2_events SELECT 'a',5,'2026-12-24','10','fill',body FROM checked WHERE line=3;
 INSERT INTO manager_v2_events SELECT 'a',6,'2026-12-24','10','fill',body||'{"order":"6"}' FROM checked WHERE line=4;`)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = tx.Exec(ctx, matchOrdersSQL, "a"); err != nil {
		t.Fatal(err)
	}
	var got string
	if err = tx.QueryRow(ctx, "SELECT string_agg(comparison,',' ORDER BY line) FROM manager_v2_proofs WHERE run='a'").Scan(&got); err != nil || got != "extra,missing,mismatch,duplicate,matched" {
		t.Fatal(got, err)
	}
}

func TestEventUpgrade(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	if _, err := db.Exec(ctx, "UPDATE manager_installation SET version=1;DROP TABLE manager_v2_checks"); err != nil {
		t.Fatal(err)
	}
	if verifyProfile(ctx, db, "demo") == nil {
		t.Fatal("missing schema accepted")
	}
	if err := initialize(ctx, db); err != nil {
		t.Fatal(err)
	}
	if err := verifyProfile(ctx, db, "demo"); err != nil {
		t.Fatal(err)
	}
}

func TestCapitalDifferenceAndMissingReceipt(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	tx, err := db.Begin(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback(ctx)
	_, err = tx.Exec(ctx, `CREATE TEMP TABLE checked(line bigint,body jsonb) ON COMMIT DROP;
 INSERT INTO checked SELECT row_number() over (), r||jsonb_build_object('account','10','generation',i::text,'cut','42','day','20261224','receipt',CASE WHEN i=2 THEN 'unknown' ELSE 'confirmed' END)
 FROM generate_series(1,2)i CROSS JOIN jsonb_array_elements('[
 {"kind":"order","internal":"1","external":"1","reserved":"1"},
 {"kind":"cost","used_margin":"200","fee":"5","frozen_margin":"100","frozen_fees":"2"},
 {"kind":"effective","lots":"2"},
 {"kind":"funds","opening":"1000","balance":"996","available":"694","filled":"2","working":"1","used_margin":"200","fee":"4","frozen_margin":"100","frozen_fees":"2","margin_rate":"100","fee_rate":"2"}]')r`)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = tx.Exec(ctx, matchCapitalSQL, "offline"); err != nil {
		t.Fatal(err)
	}
	var diff string
	if err = tx.QueryRow(ctx, "SELECT string_agg(comparison||'/'||(body->>'fee_delta'),',' ORDER BY line) FROM manager_v2_proofs").Scan(&diff); err != nil || diff != "mismatch/-1,unknown/-1" {
		t.Fatal(err, diff)
	}
}

func TestFIFOReverseAndReprice(t *testing.T) {
	var s segmentFIFO
	for _, l := range []fifoFill{{2, 95}, {3, 100}, {-4, 105}, {-3, 101}, {1, 99}, {0, 0}} {
		side := "buy"
		if l.qty < 0 {
			side = "sell"
			l.qty = -l.qty
		}
		if err := s.apply(side, l.qty, l.price); err != nil {
			t.Fatal(err)
		}
	}
	if s.net.String() != "-1" || s.spread.String() != "33" || s.closed.String() != "6" || len(s.layers) != 1 || s.layers[0] != (fifoFill{-1, 101}) {
		t.Fatal("unexpected FIFO result")
	}
	if s.apply("", 1, 99) == nil || s.apply("buy", 1, 0) == nil || s.apply("sell", 0, 99) == nil {
		t.Fatal("missing basis accepted")
	}
}
