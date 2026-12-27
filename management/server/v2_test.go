package main

import (
	"encoding/json"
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
		raw := c.call("GET", "monitor/evidence?kind=fill&account=10", "", 200)
		var snapshot struct {
			Cut   string
			Total int
			Items []observation
		}
		if err = json.Unmarshal(raw.Body.Bytes(), &snapshot); err != nil || snapshot.Total == 0 || snapshot.Cut == "" {
			t.Fatal(err, snapshot.Total)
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
