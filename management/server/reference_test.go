package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5"
)

func refQuery(c *clientFixture, query string, total int) []opsRecord {
	c.t.Helper()
	w := c.call("GET", "ops/"+query, "", 200)
	var result struct {
		Items []opsRecord
		Total int
	}
	if err := json.Unmarshal(w.Body.Bytes(), &result); err != nil || result.Total != total || len(result.Items) != min(20, total) {
		c.t.Fatalf("%s: got total=%d, rows=%d, want %d (%v)", query, result.Total, len(result.Items), total, err)
	}
	return result.Items
}

func refSave(c *clientFixture, kind string, version int, fields string, status int) *httptest.ResponseRecorder {
	c.t.Helper()
	method := "POST"
	if version > 0 {
		method = "PUT"
	}
	body := fmt.Sprintf(`{"fields":%s,"version":%d,"reason":"核验第二期资料"}`, fields, version)
	return c.call(method, "ops/"+kind, body, status)
}

func TestReferenceQueriesAndRelations(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("viewer")
	for kind, table := range opsTables {
		w := c.call("GET", "ops/"+kind, "", 200)
		var page struct{ Items []opsRecord }
		if err := json.Unmarshal(w.Body.Bytes(), &page); err != nil || len(page.Items) == 0 {
			t.Fatalf("missing sample %s (%v)", kind, err)
		}
		for _, r := range page.Items {
			ch := opsChange{r, "资料核对"}
			if msg := table.validate(&ch); msg != "" {
				t.Fatalf("invalid fixture %s: %v %s", kind, r.Fields, msg)
			}
		}
	}
	const currency = `{"code":"ZZZ","name":"测试币种","digits":"8","rounding":"half_even"}`
	refSave(&c, "currency", 0, currency, 403)
	c.signIn("admin")
	refSave(&c, "currency", 0, strings.Replace(currency, "\"8\"", "\"9\"", 1), 400)
	refSave(&c, "currency", 0, currency, 200)
	refSave(&c, "currency", 1, strings.Replace(currency, "half_even", "truncate", 1), 200)
	refSave(&c, "currency", 1, currency, 409)
	refSave(&c, "region", 0, `{"code":"OFF","country":"国家","area":"地区","regulator":"模拟市场"}`, 200)
	refSave(&c, "category", 0, `{"code":"TEST","name":"测试类别"}`, 200)
	const exchange = `{"code":"TST","name":"测试交易所","timezone":"UTC","region":"OFF"}`
	refSave(&c, "exchange", 0, strings.Replace(exchange, "OFF", "MISSING", 1), 400)
	refSave(&c, "exchange", 0, exchange, 200)
	const product = `{"code":"FXT","market":"TST","name":"示例品种","currency":"ZZZ","category":"TEST"}`
	refSave(&c, "product", 0, strings.Replace(product, "ZZZ", "QQQ", 1), 400)
	refSave(&c, "product", 0, strings.Replace(product, "TEST", "MISSING", 1), 400)
	refSave(&c, "product", 0, product, 200)
	refQuery(&c, "product?category=TEST&market=TST&currency=ZZZ", 1)
	refQuery(&c, "product?q=FXT&market=DCE", 0)
	refSave(&c, "contract", 0, `{"code":"FXT2801","product":"FXT","expires":"2028-01-21","multiplier":"10","tick":"0.00000001"}`, 200)
	const option = `{"contract":"FXT2801","underlying":"IF2701","side":"put","strike":"0.00000001","exercise":"american"}`
	refSave(&c, "option", 0, strings.Replace(option, "IF2701", "FXT2801", 1), 400)
	refSave(&c, "option", 0, strings.Replace(option, "IF2701", "MISSING", 1), 400)
	refSave(&c, "option", 0, strings.Replace(option, "put", "sell", 1), 400)
	refSave(&c, "option", 0, option, 200)
	refQuery(&c, "option?q=认沽", 1)
	refSave(&c, "lifecycle", 0, `{"contract":"FXT2801","day":"2027-01-04","stage":"listed","note":""}`, 200)
	refSave(&c, "lifecycle", 0, `{"contract":"FXT2801","day":"2027-01-05","stage":"suspended","note":"测试"}`, 200)
	if refQuery(&c, "lifecycle?contract=FXT2801", 2)[0].Fields["stage"] != "suspended" {
		t.Fatal("incorrect lifecycle chronology")
	}
	const rule = `{"contract":"FXT2801","day":"2027-01-04","minlots":"10","maxlots":"20","lowerlimit":"20.99999998","upperlimit":"20.99999999"}`
	refSave(&c, "rule", 0, strings.Replace(rule, "\"10\"", "\"21\"", 1), 400)
	refSave(&c, "rule", 0, strings.Replace(rule, "20.99999999", "20.99999998", 1), 400)
	refSave(&c, "rule", 0, rule, 200)
	const price = `{"contract":"FXT2801","day":"2027-01-04","prevclose":"20","prevsettle":"19.8","settlement":"9999999999.99999999"}`
	refSave(&c, "price", 0, price, 200)
	if refQuery(&c, "price?contract=FXT2801", 1)[0].Fields["settlement"] != "9999999999.99999999" {
		t.Fatal("rounded price")
	}
	const mapping = `{"counter":"LAB","entity":"contract","internal":"FXT2801","external":"Lab-1"}`
	refSave(&c, "mapping", 0, strings.Replace(mapping, "contract", "product", 1), 400)
	refSave(&c, "mapping", 0, mapping, 200)
	refSave(&c, "mapping", 0, strings.Replace(mapping, "FXT2801", "IF2701", 1), 409)
	if _, err := db.Exec(t.Context(), `INSERT INTO manager_ops_category(code,name) SELECT 'AA'||n,'TST' FROM generate_series(1,22)n;
       INSERT INTO manager_ops_category(code,name) VALUES('TST','命中优先')`); err != nil {
		t.Fatal(err)
	}
	if refQuery(&c, "category?q=tst", 23)[0].Fields["code"] != "TST" {
		t.Fatal("exact code must be first")
	}
}

func TestReferenceFXHistory(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const fx = `{"base":"EUR","quote":"JPY","day":"2028-06-23","rate":"0.00000001"}`
	const query = "fx?base=EUR&quote=JPY&day=2028-06-23"
	refSave(&c, "fx", 0, strings.Replace(fx, "JPY", "QQQ", 1), 400)
	refSave(&c, "fx", 0, fx, 200)
	refSave(&c, "fx", 1, strings.Replace(fx, "0.00000001", "0.00000002", 1), 200)
	refQuery(&c, query+"&basis=settlement", 0)
	refQuery(&c, query+"&basis=realtime", 0)
	realtime := strings.Replace(fx, `"rate":`, `"basis":"realtime","rate":`, 1)
	refSave(&c, "fx", 0, realtime, 200)
	refQuery(&c, query+"&basis=settlement", 0)
	refSave(&c, "fx", 0, strings.NewReplacer("realtime", "settlement", "0.00000001", "0.00000003").Replace(realtime), 200)
	for basis, want := range map[string]string{"realtime": "0.00000001", "legacy": "0.00000002", "settlement": "0.00000003"} {
		got := refQuery(&c, query+"&basis="+basis, 1)[0]
		if got.Fields["rate"] != want {
			t.Fatalf("wrong %s rate %v", basis, got)
		}
	}
	refQuery(&c, "fx?base=JPY&quote=EUR&day=2028-06-23&basis=settlement", 0)
	refQuery(&c, "fx?base=EUR&quote=JPY&day=2028-06-24&basis=settlement", 0)
	c.call("GET", "ops/"+query+"&basis=settlement&basis=legacy", "", 400)
	var target string
	if err := db.QueryRow(t.Context(), "SELECT target FROM manager_audit WHERE action='修改汇率'").Scan(&target); err != nil || target != "EUR / JPY / 2028-06-23" {
		t.Fatalf("legacy identity %q (%v)", target, err)
	}
}

func TestReferenceSessionDSTAndOverlap(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const market = `{"code":"EXT","name":"时区试验","timezone":"America/New_York","region":"UNKNOWN"}`
	refSave(&c, "exchange", 0, market, 200)
	const calendar = `{"market":"EXT","day":"2026-03-08","state":"open","daytype":"special","note":"测试时间"}`
	refSave(&c, "calendar", 0, strings.Replace(calendar, "special", "holiday", 1), 400)
	const slot = `{"market":"EXT","day":"2026-03-08","slot":"AM","phase":"day","startday":"2026-03-08","starttime":"02:30","endday":"2026-03-08","endtime":"04:00"}`
	refSave(&c, "session", 0, slot, 400)
	refSave(&c, "calendar", 0, calendar, 200)
	refSave(&c, "session", 0, slot, 400)
	refSave(&c, "calendar", 0, strings.ReplaceAll(calendar, "03-08", "11-01"), 200)
	refSave(&c, "session", 0, strings.NewReplacer("03-08", "11-01", "02:30", "01:30").Replace(slot), 400)
	refSave(&c, "exchange", 1, strings.Replace(market, "America/New_York", "UTC", 1), 200)
	refSave(&c, "session", 0, slot, 200)
	refSave(&c, "exchange", 2, market, 400)
	if refQuery(&c, "exchange?code=EXT", 1)[0].Fields["timezone"] != "UTC" {
		t.Fatal("invalidating timezone persisted")
	}
	refSave(&c, "session", 1, strings.Replace(slot, "04:00", "02:29", 1), 400)
	refSave(&c, "session", 1, strings.Replace(slot, "04:00", "05:00", 1), 200)
	refSave(&c, "session", 0, strings.NewReplacer("AM", "B", "02:30", "04:59", "04:00", "06:00").Replace(slot), 400)
	refSave(&c, "session", 0, strings.NewReplacer("AM", "B", "02:30", "05:00", "04:00", "06:00").Replace(slot), 200)
	const night = `{"market":"EXT","day":"2026-03-08","slot":"N","phase":"night","startday":"2026-03-07","starttime":"23:00","endday":"2026-03-08","endtime":"02:30"}`
	refSave(&c, "session", 0, night, 200)
	refSave(&c, "calendar", 0, strings.ReplaceAll(calendar, "03-08", "03-07"), 200)
	refSave(&c, "session", 0, strings.Replace(night, `"day":"2026-03-08"`, `"day":"2026-03-07"`, 1), 400)
	refSave(&c, "calendar", 1, strings.Replace(calendar, "open", "closed", 1), 200)
	extra := strings.NewReplacer("AM", "C", "02:30", "08:00", "04:00", "09:00").Replace(slot)
	refSave(&c, "session", 0, extra, 400)
	refSave(&c, "session", 0, strings.Replace(extra, `"phase":"day"`, `"phase":"break"`, 1), 200)
}

func TestReferenceConcurrentSessionWrites(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	ready := make(chan struct{}, 2)
	start := make(chan struct{})
	results := make(chan error, 2)
	for _, slot := range []string{"EARLY1", "EARLY2"} {
		go func() {
			f := map[string]string{"market": "CFFEX", "day": "2026-12-25", "slot": slot, "phase": "day", "startday": "2026-12-25", "starttime": "06:00", "endday": "2026-12-25", "endtime": "07:00"}
			ready <- struct{}{}
			<-start
			results <- pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
				_, err := opsTables["session"].write(ctx, tx, "admin", opsChange{opsRecord{f, 0}, "并发交易时段"})
				return err
			})
		}()
	}
	<-ready
	<-ready
	close(start)
	a, b := <-results, <-results
	if !(a == nil && errors.Is(b, sessionCollision) || b == nil && errors.Is(a, sessionCollision)) {
		t.Fatalf("expected one commit and one conflict: %v, %v", a, b)
	}
}

func TestReferenceUpgradeUnclassified(t *testing.T) {
	db := testDB(t)
	ctx := context.Background()
	// Restore the original columns in this isolated schema. Simulate a database
	// with a non-seeded currency and versioned but uncategorized historical FX.
	if _, err := db.Exec(ctx, `
        ALTER TABLE manager_ops_exchange DROP COLUMN region;
        ALTER TABLE manager_ops_product DROP COLUMN category, DROP CONSTRAINT manager_ops_product_currency_fkey;
        ALTER TABLE manager_ops_calendar DROP COLUMN daytype;
        DELETE FROM manager_ops_fx WHERE basis<>'legacy';
        ALTER TABLE manager_ops_fx DROP COLUMN basis, DROP CONSTRAINT manager_ops_fx_base_fkey, DROP CONSTRAINT manager_ops_fx_quote_fkey;
        ALTER TABLE manager_ops_fx ADD PRIMARY KEY(base,quote,day);
        INSERT INTO manager_ops_fx(base,quote,day,rate,version) VALUES ('ABC','JPY','2021-05-06',10.12345678,7)
    `); err != nil {
		t.Fatal(err)
	}
	for range 2 {
		if err := initialize(ctx, db); err != nil {
			t.Fatal(err)
		}
	}
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	rate := refQuery(&c, "fx?base=ABC&quote=JPY&basis=legacy", 1)[0]
	if rate.Version != 7 || rate.Fields["rate"] != "10.12345678" {
		t.Fatalf("migration changed rate %+v", rate)
	}
	refQuery(&c, "fx?base=ABC&quote=JPY&basis=settlement", 0)
	money := refQuery(&c, "currency?code=ABC", 1)[0]
	if money.Fields["digits"] != "" || money.Fields["rounding"] != "" {
		t.Fatalf("invented currency policy %+v", money)
	}
	refSave(&c, "currency", 1, `{"code":"ABC","name":"补充币种","digits":"3","rounding":"truncate"}`, 200)
}
