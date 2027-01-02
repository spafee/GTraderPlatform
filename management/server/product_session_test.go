package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestProductSessionNight(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const path = "market-clock?market=SHFE&product=AG&at=2026-12-24T"
	check := func(at, state string) {
		t.Helper()
		var r marketClockResult
		w := c.call("GET", path+at+"Z", "", 200)
		if json.Unmarshal(w.Body.Bytes(), &r) != nil || r.Product != "AG" || r.State != state || (state == "session" && (r.TradingDay == nil || *r.TradingDay != "2026-12-25")) || (state != "session" && r.TradingDay != nil) {
			t.Fatal(w.Body)
		}
	}
	check("13:00:00", "session")
	c.call("GET", strings.Replace(path, "AG", "IF", 1)+"13:00:00Z", "", 404)
	const window = `{"market":"SHFE","product":"AG","day":"2026-12-25","slot":"NIGHT","arrangement":"window","openat":"2026-12-24T22:00","closeat":"2026-12-25T01:00"}`
	for _, change := range [][2]string{{"22:00", "20:59"}, {"01:00", "02:31"}, {"window", "closed"}, {"2026-12-24T22:00", "2026-12-25T01:00"}, {"AG", "IF"}} {
		refSave(&c, "productsession", 0, strings.Replace(window, change[0], change[1], 1), 400)
	}
	refSave(&c, "productsession", 0, strings.NewReplacer("NIGHT", "BREAK", "2026-12-24T22:00", "2026-12-25T11:30", "01:00", "12:30").Replace(window), 400)
	refSave(&c, "productsession", 0, window, 200)
	check("13:59:59", "productOutside")
	check("14:00:00", "session")
	check("16:59:59", "session")
	check("17:00:00", "productOutside")
	refSave(&c, "session", 1, `{"market":"SHFE","day":"2026-12-25","slot":"NIGHT","phase":"night","startday":"2026-12-24","starttime":"22:30","endday":"2026-12-25","endtime":"02:30"}`, 400)
	const closed = `{"market":"SHFE","product":"AG","day":"2026-12-25","slot":"NIGHT","arrangement":"closed","openat":"","closeat":""}`
	refSave(&c, "productsession", 1, closed, 200)
	check("14:00:00", "productClosed")
	refSave(&c, "productsession", 2, strings.Replace(closed, "closed", "inherit", 1), 200)
	check("13:00:00", "session")
}

func TestProductSessionUpgrade(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	if _, err := db.Exec(ctx, "DROP TABLE manager_ops_productsession;UPDATE manager_installation SET version=18"); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 2; i++ {
		if err := initialize(ctx, db); err != nil {
			t.Fatal(err)
		}
		if _, err := db.Exec(ctx, "SELECT 1 FROM manager_ops_productsession"); err != nil {
			t.Fatal(err)
		}
	}
}
