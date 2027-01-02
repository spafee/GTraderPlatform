package main

import (
	"context"
	"encoding/json"
	"strings"
	"testing"
	"time"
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
	applied := c.call("POST", "ops/price/import/apply", bulkBody(t, req), 200).Header().Get("X-Request-ID")
	published("4002.4", 1)
	path = pending()
	reviewed := other.call("POST", path, approve, 200).Header().Get("X-Request-ID")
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
	for _, key := range []string{applied, reviewed} {
		resp := c.call("GET", "audit/price?requestId="+key, "", 200)
		var got struct {
			Items []struct {
				ApplyRequest, ReviewRequest, Settlement, Current, State string
				PublishedVersion, CurrentVersion                        int
			}
		}
		if json.Unmarshal(resp.Body.Bytes(), &got) != nil || len(got.Items) != 1 {
			t.Fatal(resp.Body)
		}
		item := got.Items[0]
		if item.ApplyRequest != applied || item.ReviewRequest != reviewed || item.State != "approved" || item.Settlement != "4005.6" || item.PublishedVersion != 2 || item.CurrentVersion != 3 || item.Current != "4002.4" {
			t.Fatal(item)
		}
	}
	other.call("GET", "audit/price?requestId="+reviewed, "", 403)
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

// A file is one HTTP request with distinct per-contract approval chains.
func TestPriceAuditBatch(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const path = "audit/price?requestId="
	req, _ := previewFile(t, &c, "price", "csv", []byte("contract,day,prevclose,prevsettle,settlement,version\nIF2701,2026-12-25,3999.8,4000.0,4005.6,1\nAG2703,2026-12-25,98,99,100.12345678,0\n"))
	id := c.call("POST", "ops/price/import/apply", bulkBody(t, req), 200).Header().Get("X-Request-ID")
	c.call("GET", path+"bad", "", 400)
	c.call("GET", path+id+"&size=0", "", 400)
	viewer := clientFixture{t: t, r: c.r}
	viewer.signIn("viewer")
	viewer.call("GET", path+id, "", 403)
	type row struct{ Contract, Day, State, Settlement, ApplyRequest, ReplacedBy, ReviewRequest string }
	get := func(query string, count int) row {
		t.Helper()
		w := c.call("GET", path+id+query, "", 200)
		var result struct {
			Total int
			Items []row
		}
		if json.Unmarshal(w.Body.Bytes(), &result) != nil || result.Total != count || len(result.Items) != 1 || result.Items[0].ApplyRequest != id {
			t.Fatal(w.Body)
		}
		return result.Items[0]
	}
	first, second := get("&size=1", 2), get("&page=2&size=1", 2)
	if first.Contract == second.Contract || first.State != "pending" || second.State != "pending" {
		t.Fatal(first, second)
	}
	const filter = "&target=AG2703%20%2F%202026-12-25"
	if got := get(filter, 1); got.Contract != "AG2703" || got.Settlement != "100.12345678" {
		t.Fatal(got)
	}
	refSave(&c, "price", 1, `{"contract":"AG2703","day":"2026-12-25","prevclose":"98","prevsettle":"99","settlement":"101"}`, 200)
	got := get(filter, 1)
	if got.State != "stale" || got.ReplacedBy == "" || got.ReviewRequest != "" {
		t.Fatal(got)
	}
	if w := c.call("GET", path+got.ReplacedBy, "", 200); !strings.Contains(w.Body.String(), `"101"`) || strings.Contains(w.Body.String(), "IF2701") {
		t.Fatal(w.Body)
	}
}

func TestPriceReviewBatchAtomic(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	c.call("POST", "access/roles", `{"name":"批量复核岗","permissions":["accounts.read","reference.read","review"],"reason":"验证"}`, 200)
	c.call("POST", "access/groups", `{"name":"批量复核组","role":"批量复核岗","allAccounts":true,"reason":"验证"}`, 200)
	c.call("POST", "access/users", `{"username":"batchprice","enabled":true,"password":"Price-Test123","group":"批量复核组","reason":"验证"}`, 200)
	other := clientFixture{t: t, r: c.r}
	other.firstLogin("batchprice", "Price-Test123")
	const path = "price-reviews/batch"
	const first = `{"contract":"IF2701","day":"2026-12-25","prevclose":"3999.8","prevsettle":"4000.0","settlement":"4004.2"}`
	const second = `{"contract":"AG2703","day":"2026-12-24","prevclose":"98","prevsettle":"99","settlement":"100"}`
	refSave(&c, "price", 1, first, 200)
	refSave(&c, "price", 0, second, 200)
	body := func() string {
		var list struct{ Items []struct{ ID string } }
		w := other.call("GET", "price-reviews", "", 200)
		if json.Unmarshal(w.Body.Bytes(), &list) != nil || len(list.Items) != 2 {
			t.Fatal(w.Body)
		}
		return `{"ids":["` + list.Items[0].ID + `","` + list.Items[1].ID + `"],"decision":"approved","reason":"逐项核对"}`
	}
	b := body()
	other.call("POST", path, `{"ids":["1","1"],"decision":"approved","reason":"重复"}`, 400)
	c.call("POST", path, b, 403)
	// Import locks AG before IF, while IF has the lower review ID. Hold AG
	// until review waits, then verify import can still acquire IF immediately.
	func() {
		ctx, cancel := context.WithTimeout(t.Context(), 10*time.Second)
		defer cancel()
		tx, err := db.Begin(ctx)
		if err != nil {
			t.Fatal(err)
		}
		var pid int
		if err := tx.QueryRow(ctx, `SELECT pg_backend_pid() FROM manager_ops_priceinput WHERE contract='AG2703' AND day='2026-12-24' FOR UPDATE`).Scan(&pid); err != nil {
			tx.Rollback(t.Context())
			t.Fatal(err)
		}
		done := make(chan error, 1)
		go func() {
			defer tx.Rollback(t.Context())
			for {
				var waiting bool
				err := db.QueryRow(ctx, `SELECT EXISTS(SELECT FROM pg_stat_activity WHERE $1::int=ANY(pg_blocking_pids(pid)))`, pid).Scan(&waiting)
				if err != nil {
					done <- err
					return
				}
				if waiting {
					break
				}
				time.Sleep(10 * time.Millisecond)
			}
			var contract string
			done <- tx.QueryRow(ctx, `SELECT contract FROM manager_ops_priceinput WHERE contract='IF2701' AND day='2026-12-25' FOR UPDATE NOWAIT`).Scan(&contract)
		}()
		other.call("POST", path, b, 409)
		if err := <-done; err != nil {
			t.Fatal("draft lock order", err)
		}
	}()
	if body() != b {
		t.Fatal("partial decision")
	}
	refSave(&c, "rule", 0, `{"contract":"AG2703","day":"2026-12-24","minlots":"1","maxlots":"20","lowerlimit":"95","upperlimit":"105"}`, 200)
	refSave(&c, "price", 1, second, 200)
	other.call("POST", path, b, 409)
	b = body()
	id := other.call("POST", path, b, 200).Header().Get("X-Request-ID")
	other.call("POST", path, b, 409)
	var count int
	if err := db.QueryRow(t.Context(), `SELECT count(*) FROM manager_price_reviews r JOIN manager_ops_price p USING(contract,day)
 JOIN manager_audit a ON a.request_id=r.review_request AND a.target=r.contract||' / '||to_char(r.day,'YYYY-MM-DD')
 WHERE r.review_request=$1 AND r.state='approved' AND r.published_version=p.version AND p.settlement=r.settlement`, id).Scan(&count); err != nil || count != 2 {
		t.Fatal(count, err)
	}
	refSave(&c, "price", 2, first, 200)
	refSave(&c, "price", 2, second, 200)
	other.call("POST", path, strings.Replace(body(), "approved", "rejected", 1), 200)
	if err := db.QueryRow(t.Context(), `SELECT count(*) FROM manager_price_reviews WHERE state='rejected' AND published_version IS NULL`).Scan(&count); err != nil || count != 2 {
		t.Fatal(count, err)
	}
}
