package main

import (
	"strings"
	"testing"
)

func TestProductSpecTemplate(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const spec = `{"product":"M","multiplier":"11","tick":"0.00000001","tradeunit":"吨/手"}`
	for _, bad := range [][2]string{{"吨/手", ""}, {"吨/手", strings.Repeat("吨", 41)}, {"0.00000001", "0.000000001"}, {"11", "0"}, {"M", "UNKNOWN"}} {
		refSave(&c, "productspec", 0, strings.Replace(spec, bad[0], bad[1], 1), 400)
	}
	refSave(&c, "productspec", 0, spec, 200)
	refSave(&c, "productspec", 0, spec, 409)
	ctx := t.Context()
	if err := initialize(ctx, db); err != nil {
		t.Fatal(err)
	}
	w := c.call("GET", "ops/productspec?product=M", "", 200)
	if !strings.Contains(w.Body.String(), "0.00000001") || strings.Contains(w.Body.String(), "千克/手") {
		t.Fatal(w.Body)
	}
	var ok bool
	if err := db.QueryRow(ctx, "SELECT multiplier=10 AND tick=1 FROM manager_ops_contract WHERE code='M2705'").Scan(&ok); err != nil || !ok {
		t.Fatal(ok, err)
	}
}
