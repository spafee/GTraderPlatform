package main

import (
	"encoding/csv"
	"encoding/json"
	"strconv"
	"testing"
)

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
