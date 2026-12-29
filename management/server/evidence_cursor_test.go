package main

import (
	"encoding/csv"
	"encoding/json"
	"strconv"
	"strings"
	"testing"
)

func TestUnpairedCorrections(t *testing.T) {
	t.Setenv("MANAGER_OBSERVATION_RUN", "sim1")
	t.Setenv("MANAGER_OBSERVATION_DIR", t.TempDir())
	ctx, db := t.Context(), testDB(t)
	tx, err := db.Begin(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback(ctx)
	// A regular extra already owns a negative line. Neither its presence
	// nor the same execution number in another session proves the target.
	_, err = tx.Exec(ctx, `CREATE TEMP TABLE checked(line bigint,body jsonb) ON COMMIT DROP;
    INSERT INTO checked VALUES(1,'{"kind":"fill","day":"20261224","generation":"7","account":"11","venue":"7","session":"108","execution":"15"}');
    INSERT INTO manager_v2_checks(run,observed,segments,confirmed,frozen) VALUES('sim1',6,2,1,true);
    INSERT INTO manager_v2_events VALUES ('sim1',1,'2026-12-24','11','submit','{"kind":"submit","day":"20261224","account":"11","order":"949","event":"1"}')`)
	if err != nil {
		t.Fatal(err)
	}
	r := correctionObservation("reverse")
	r["sequence"], r["source_sequence"], r["correction"], r["execution"] = "6", "3", "3", "777"
	r["internal_note"], r["receipt"], r["cut"] = "private-marker", "confirmed", "20"
	if _, err = tx.Exec(ctx, `INSERT INTO manager_v2_events VALUES
    ('sim1',2,'2026-12-24','11','fill','{"kind":"fill","day":"20261224","generation":"7","book":"301","instrument":"100","order":"949","event":"2","sequence":"2","lots":"2","side":"buy","price_ticks":"100","account":"11","venue":"7","venue_session":"107","execution":"777"}'),
    ('sim1',3,'2026-12-24','12','fill','{"kind":"fill","day":"20261224","generation":"7","book":"301","instrument":"100","order":"949","event":"3","sequence":"3","lots":"2","side":"buy","price_ticks":"100","account":"12","venue":"7","venue_session":"107","execution":"777"}'),
    ('sim1',5,'2026-12-24','','correction',$1),('sim1',6,'2026-12-24','11','correction',$2),
    ('other',6,'2026-12-24','','correction',$2)`, correctionObservation("replace"), r); err != nil {
		t.Fatal(err)
	}
	for _, query := range []string{matchOrdersSQL, matchCorrectionsSQL} {
		if _, err = tx.Exec(ctx, query, "sim1"); err != nil {
			t.Fatal(err)
		}
	}
	if err = tx.Commit(ctx); err != nil {
		t.Fatal(err)
	}
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const path = "monitor/evidence?differences=1&kind=correction"
	var view struct {
		Cut                           string
		Total, Differences, Confirmed int
		Frozen                        bool
		Items                         []observation
	}
	reply := c.call("GET", path, "", 200)
	if err = json.Unmarshal(reply.Body.Bytes(), &view); err != nil || view.Total != 2 || view.Differences != 2 ||
		len(view.Items) != 2 || !view.Frozen || view.Confirmed != 1 {
		t.Fatalf("unpaired corrections: %+v err=%v", view, err)
	}
	for i, row := range view.Items {
		if row.text("comparison") != "extra" || !strings.HasPrefix(row.text("sequence"), "-") ||
			row.text("observed_sequence") != strconv.Itoa(i+5) || row.text("source_sequence") != strconv.Itoa(i+2) ||
			row.text("venue_session") != "107" || row["receipt"] != nil || row["cut"] != nil || row.text("account") != "" {
			t.Fatal(row)
		}
	}
	if view.Items[0].text("reported_account") != "11" || view.Items[1].text("change") != "reverse" ||
		strings.Contains(reply.Body.String(), "private-marker") {
		t.Fatal(view.Items)
	}
	out := c.call("GET", path+"&export=1&cut="+view.Cut, "", 200)
	rows, err := csv.NewReader(out.Body).ReadAll()
	if err != nil || len(rows) != 3 || rows[1][4] != "" || rows[1][8] != "" || rows[1][9] != "extra" ||
		strings.Contains(rows[2][10], "private-marker") {
		t.Fatal("unexpected export", rows, err)
	}
	reply = c.call("GET", path+"&account=11", "", 200)
	if err = json.Unmarshal(reply.Body.Bytes(), &view); err != nil || view.Total != 0 {
		t.Fatal("unresolved correction assigned to the reported account", view, err)
	}
}

func TestEvidenceSignedCursor(t *testing.T) {
	t.Setenv("MANAGER_OBSERVATION_RUN", "sim1")
	t.Setenv("MANAGER_OBSERVATION_DIR", t.TempDir())
	db := testDB(t)
	ctx := t.Context()
	tx, err := db.Begin(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback(ctx)
	// Let the real matcher assign positive proof lines and negative extras.
	_, err = tx.Exec(ctx, `CREATE TEMP TABLE checked(line bigint,body jsonb) ON COMMIT DROP;
    INSERT INTO checked SELECT i,jsonb_build_object('day','20261224','generation','7','account','10','order',i::text,'kind','submit','event',i::text)
      FROM generate_series(1,52) i;
    INSERT INTO manager_v2_events SELECT 'sim1',i,'2026-12-24','10','fill',
      jsonb_build_object('day','20261224','generation','7','account','10','order',i::text,'kind','fill','event',i::text)
      FROM generate_series(1,51) i;
    INSERT INTO manager_v2_checks(run,observed,segments,confirmed,frozen) VALUES('sim1',51,1,1,false)`)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = tx.Exec(ctx, matchOrdersSQL, "sim1"); err != nil {
		t.Fatal(err)
	}
	if err = tx.Commit(ctx); err != nil {
		t.Fatal(err)
	}

	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const path = "monitor/evidence?differences=1"
	var cut string
	for _, scope := range []struct {
		filter   string
		positive int
	}{{"&kind=fill", 0}, {"", 52}} {
		total := scope.positive + 51
		query := path + scope.filter
		for offset := 0; offset < total; offset += 50 {
			var page struct {
				Cut                string
				Total, Differences int
				Items              []observation
				More               bool
			}
			reply := c.call("GET", query, "", 200)
			if err := json.Unmarshal(reply.Body.Bytes(), &page); err != nil {
				t.Fatal(err)
			}
			if cut == "" {
				cut = page.Cut
			}
			if cut == "" || page.Cut != cut || page.Total != total || page.Differences != total ||
				len(page.Items) != min(50, total-offset) || page.More != (offset+50 < total) {
				t.Fatalf("inconsistent page %q at %d", scope.filter, offset)
			}
			for i, row := range page.Items {
				line := scope.positive - offset - i
				comparison := "missing"
				if line <= 0 {
					line--
					comparison = "extra"
				}
				if row.text("sequence") != strconv.Itoa(line) || row.text("comparison") != comparison {
					t.Fatalf("wanted line %d %s, got %v", line, comparison, row)
				}
			}
			query = path + scope.filter + "&cut=" + cut + "&before=" + page.Items[len(page.Items)-1].text("sequence")
		}
	}
	out := c.call("GET", path+"&kind=fill&export=1&cut="+cut, "", 200)
	rows, err := csv.NewReader(out.Body).ReadAll()
	if err != nil || len(rows) != 52 {
		t.Fatal("unexpected export", len(rows), err)
	}
	for i, row := range rows[1:] {
		var proof observation
		if len(row) != 11 || row[0] != cut || json.Unmarshal([]byte(row[10]), &proof) != nil ||
			proof.text("sequence") != strconv.Itoa(-i-1) || proof.text("comparison") != "extra" {
			t.Fatalf("incorrect snapshot or proof on export row %d", i+1)
		}
	}
	for _, v := range []string{"0", "-0", "x", "-9223372036854775809", "9223372036854775808"} {
		c.call("GET", path+"&before="+v+"&cut="+cut, "", 400)
	}
	c.call("GET", path+"&before=-50", "", 409)
	if _, err = db.Exec(ctx, `UPDATE manager_v2_checks SET captured_at=captured_at+interval '1 second' WHERE run='sim1'`); err != nil {
		t.Fatal(err)
	}
	c.call("GET", path+"&before=-50&cut="+cut, "", 409)
	c.call("GET", path+"&export=1&cut="+cut, "", 409)
}
