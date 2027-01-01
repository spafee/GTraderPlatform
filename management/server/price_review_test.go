package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestPriceReviewPublication(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	c.call("POST", "access/roles", `{"name":"价格复核岗","permissions":["accounts.read","reference.read","review"],"reason":"测试"}`, 200)
	c.call("POST", "access/groups", `{"name":"价格复核组","role":"价格复核岗","allAccounts":true,"reason":"测试"}`, 200)
	c.call("POST", "access/users", `{"username":"pricecheck","enabled":true,"password":"Price-Test123","group":"价格复核组","reason":"测试"}`, 200)
	other := clientFixture{t: t, r: c.r}
	other.firstLogin("pricecheck", "Price-Test123")
	const original = `{"contract":"IF2701","day":"2026-12-25","prevclose":"3999.8","prevsettle":"4000.0","settlement":"4002.4"}`
	const approve = `{"decision":"approved","reason":"核对原始价格"}`
	const reject = `{"decision":"rejected","reason":"重新核对"}`
	published := func(price string, version int) {
		t.Helper()
		var ok bool
		if err := db.QueryRow(t.Context(), `SELECT settlement=$1::text::numeric AND version=$2 FROM manager_ops_price WHERE contract='IF2701' AND day='2026-12-25'`, price, version).Scan(&ok); err != nil || !ok {
			t.Fatal(price, version, err)
		}
	}
	pending := func() string {
		t.Helper()
		var result struct{ Items []struct{ ID string } }
		w := other.call("GET", "price-reviews", "", 200)
		if json.Unmarshal(w.Body.Bytes(), &result) != nil || len(result.Items) != 1 {
			t.Fatal(w.Body)
		}
		return "price-reviews/" + result.Items[0].ID + "/review"
	}
	save := func(v int, price string) string {
		t.Helper()
		refSave(&c, "price", v, strings.Replace(original, "4002.4", price, 1), 200)
		return pending()
	}
	viewer := clientFixture{t: t, r: c.r}
	viewer.signIn("viewer")
	viewer.call("GET", "price-reviews", "", 403)
	path := save(1, "4004.2")
	published("4002.4", 1)
	c.call("POST", path, approve, 403)
	w := other.call("GET", "approvals?kind=price", "", 200)
	if !strings.Contains(w.Body.String(), "4004.2") {
		t.Fatal(w.Body)
	}
	bad := save(2, "4004.21")
	other.call("POST", path, approve, 409)
	other.call("POST", bad, approve, 409)
	other.call("POST", bad, reject, 200)
	published("4002.4", 1)
	req, _ := previewFile(t, &c, "price", "csv", []byte("contract,day,prevclose,prevsettle,settlement,version\nIF2701,2026-12-25,3999.8,4000.0,4005.6,3\n"))
	if w := other.call("GET", "price-reviews", "", 200); !strings.Contains(w.Body.String(), `"total": 0`) && !strings.Contains(w.Body.String(), `"total":0`) {
		t.Fatal(w.Body)
	}
	c.call("POST", "ops/price/import/apply", bulkBody(t, req), 200)
	published("4002.4", 1)
	path = pending()
	other.call("POST", path, approve, 200)
	other.call("POST", path, approve, 409)
	published("4005.6", 2)
	var hist struct{ Items []bulkVersion }
	w = c.call("GET", "ops/price/versions?contract=IF2701&day=2026-12-25", "", 200)
	if json.Unmarshal(w.Body.Bytes(), &hist) != nil || len(hist.Items) != 3 {
		t.Fatal(w.Body)
	}
	c.call("POST", "ops/price/rollback/"+hist.Items[2].ID, `{"version":4,"fields":`+strings.Replace(original, "4002.4", "4005.6", 1)+`,"reason":"恢复基准价"}`, 200)
	published("4005.6", 2)
	other.call("POST", pending(), approve, 200)
	published("4002.4", 3)
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	published("4002.4", 3)
	w = c.call("GET", "ops/price?contract=IF2701", "", 200)
	if !strings.Contains(w.Body.String(), `"published":"4002.4"`) || !strings.Contains(w.Body.String(), `"state":"approved"`) {
		t.Fatal(w.Body)
	}

	// A first publication needs a real price band and cannot use the prior
	// day's published price. A failed review leaves the application pending.
	refSave(&c, "price", 0, `{"contract":"AG2703","day":"2026-12-24","prevclose":"98","prevsettle":"99","settlement":"100"}`, 200)
	first := pending()
	other.call("POST", first, approve, 409)
	refSave(&c, "rule", 0, `{"contract":"AG2703","day":"2026-12-24","minlots":"1","maxlots":"20","lowerlimit":"95","upperlimit":"105"}`, 200)
	other.call("POST", first, approve, 200)
	w = c.call("GET", "ops/price?contract=AG2703", "", 200)
	if !strings.Contains(w.Body.String(), `"published":"100"`) {
		t.Fatal(w.Body)
	}
}

func TestPriceReviewMissingAndUpgrade(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	if _, err := db.Exec(ctx, "TRUNCATE manager_ops_priceinput CASCADE;UPDATE manager_installation SET version=21"); err != nil {
		t.Fatal(err)
	}
	if err := initialize(ctx, db); err != nil {
		t.Fatal(err)
	}
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	w := c.call("GET", "ops/price?contract=IF2701", "", 200)
	if !strings.Contains(w.Body.String(), `"state":"legacy"`) {
		t.Fatal(w.Body)
	}
	refSave(&c, "price", 0, `{"contract":"AG2703","day":"2026-12-25","prevclose":"98","prevsettle":"99","settlement":"100"}`, 200)
	if err := initialize(ctx, db); err != nil {
		t.Fatal(err)
	}
	var count int
	if err := db.QueryRow(ctx, "SELECT count(*) FROM manager_ops_price WHERE contract='AG2703'").Scan(&count); err != nil || count != 0 {
		t.Fatal(err, count)
	}
}
