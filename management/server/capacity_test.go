package main

import (
	"encoding/json"
	"os"
	"reflect"
	"strconv"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

// Explicit opt-in. A normal laptop run is diagnostic only. Performance
// acceptance uses the hosted Ubuntu Release job with the same data recipe.
func TestMillionReport(t *testing.T) {
	if os.Getenv("MANAGER_CAPACITY_TEST") != "1" {
		t.Skip("set MANAGER_CAPACITY_TEST=1 on an isolated database")
	}
	if os.Getenv("GTRADER_ENFORCE_PERFORMANCE") == "1" {
		t.Log("Ubuntu Release measurement, existing report deadlines apply")
	} else {
		t.Log("diagnostic measurement only")
	}
	db := testDB(t)
	ctx := t.Context()
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	_, err := db.Exec(ctx, `INSERT INTO manager_accounts(id,name,group_name,status)
 SELECT (75000000+n)::text,'统计验证'||n::text,'量化策略','正常' FROM generate_series(1,10000)n;
 INSERT INTO manager_history(account_id,trade_day,equity,margin,pnl)
 SELECT (75000000+n)::text,DATE '2025-01-01'+d,100.01,40.00,0.01 FROM generate_series(1,10000)n CROSS JOIN generate_series(0,99)d;
 ANALYZE manager_history; ANALYZE manager_accounts`)
	if err != nil {
		t.Fatal(err)
	}
	query := reportQuery{Kind: "monthly", From: "2025-01-01", To: "2025-04-30", Period: "month", Groups: []string{"period", "currency"}, Filters: map[string]string{}}
	load := func(name string, req reportRequest) reportResult {
		t.Helper()
		start := time.Now()
		w := c.call("POST", "reports/query", bulkBody(t, req), 200)
		var result reportResult
		if err := json.Unmarshal(w.Body.Bytes(), &result); err != nil {
			t.Fatal(err)
		}
		t.Logf("%s: rows=%d, page=%d, bytes=%d, elapsed=%v", name, result.Total, len(result.Items), w.Body.Len(), time.Since(start))
		return result
	}
	checkPlan := func(prepared bool) {
		t.Helper()
		err := pgx.BeginTxFunc(ctx, db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
			p, _, err := reportPrincipal(ctx, tx, "admin")
			if err != nil {
				return err
			}
			k, err := query.validate(p)
			if err != nil {
				return err
			}
			snap, err := reportSnapshot(ctx, tx, p, k, query)
			if err != nil {
				return err
			}
			if snap.prepared != prepared {
				t.Errorf("incorrect monthly source, prepared=%t", snap.prepared)
			}
			return nil
		})
		if err != nil {
			t.Fatal(err)
		}
	}
	checkPlan(false)
	raw := load("raw", reportRequest{Query: query})
	if raw.Total != 4 || len(raw.Items) != 4 {
		t.Fatal(raw.Total)
	}
	for i, row := range raw.Items {
		if row["samples"] != []string{"310000", "280000", "310000", "100000"}[i] || row["accounts"] != "10000" || row["equity"] != "1000100.00" || row["pnl"] != []string{"3100.00", "2800.00", "3100.00", "1000.00"}[i] {
			t.Fatal("unexpected total", row)
		}
	}
	start := time.Now()
	if err = refreshPendingHistory(ctx, db); err != nil {
		t.Fatal(err)
	}
	t.Log("monthly refresh", time.Since(start))
	checkPlan(true)
	prepared := load("monthly materialized", reportRequest{Query: query})
	if !reflect.DeepEqual(raw.Items, prepared.Items) {
		t.Fatalf("monthly differs %v %v", raw.Items, prepared.Items)
	}
	query.Detail = true
	for _, n := range []int{1, 10000} {
		d := load("detail "+strconv.Itoa(n), reportRequest{Query: query, Page: n, Size: 100})
		if d.Total != 1000000 || len(d.Items) != 100 {
			t.Fatal(d.Total, len(d.Items))
		}
		day, first := "2025-01-01", 75000001
		if n == 10000 {
			day, first = "2025-04-10", 75009901
		}
		for i, row := range d.Items {
			if row["day"] != day || row["account"] != strconv.Itoa(first+i) {
				t.Fatalf("unexpected row at page %d index %d: %v", n, i, row)
			}
		}
	}
}
