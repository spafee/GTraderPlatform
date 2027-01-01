package main

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

func TestPreopenScenario(t *testing.T) {
	f, q := familyFixture(t)
	a := &f.admin
	s := openingScenario{Account: q.Account, Trader: q.Trader, Day: q.Day, Contract: q.Contract, Price: q.Price, At: q.At}
	const path = "mandates/preopen"
	f.reviewer.call("POST", path, bulkBody(t, s), 403)
	a.call("POST", path, strings.Replace(bulkBody(t, s), "{", `{"lots":1,`, 1), 400)
	probe := func(s openingScenario) map[string]openingCheck {
		t.Helper()
		w := a.call("POST", path, bulkBody(t, s), 200)
		var out openingReport
		if json.Unmarshal(w.Body.Bytes(), &out) != nil || out.Scenario != s || out.Checked.IsZero() || len(out.Items) == 0 || w.Header().Get("Cache-Control") != "no-store" {
			t.Fatal(w.Body)
		}
		items := map[string]openingCheck{}
		for _, x := range out.Items {
			if _, ok := items[x.Item]; ok || x.Detail == "" {
				t.Fatal(x)
			}
			items[x.Item] = x
		}
		return items
	}
	before := probe(s)
	if before["授权回执"].State != "blocked" || before["登录策略"].State != "blocked" || before["一手买开试算"].State != "blocked" {
		t.Fatal(before)
	}
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	pub, _, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	const pathDevice = "mandates/devices"
	const mac = "02:00:00:00:02:80"
	key := base64.StdEncoding.EncodeToString(pub)
	a.call("POST", pathDevice, bulkBody(t, map[string]any{"trader": q.Trader, "window": traderWindow{}, "restricted": true, "addresses": []string{mac}, "keys": []string{key}, "reason": "核对终端"}), 200)
	var view deviceView
	if json.Unmarshal(a.call("GET", pathDevice+"?trader=T01", "", 200).Body.Bytes(), &view) != nil || view.Pending == nil {
		t.Fatal("device proposal")
	}
	f.reviewer.call("POST", pathDevice, bulkBody(t, map[string]any{"trader": q.Trader, "version": view.Pending.Version, "decision": "approved", "reason": "复核终端"}), 200)
	got := probe(s)
	if got["登录策略"].State != "ok" || strings.Contains(bulkBody(t, got), mac) || strings.Contains(bulkBody(t, got), key) {
		t.Fatal("device check", got["登录策略"])
	}
	for _, k := range []string{"交易账户", "授权回执", "合约", "交易日与时段", "柜台路由", "保证金与手续费", "结算汇率", "一手买开试算"} {
		if got[k].State != "ok" {
			t.Fatal(k, got)
		}
	}
	if got["柜台连接"].State != "review" || got["上日结算"].State != "review" {
		t.Fatal(got)
	}
	if got["品种规格"].State != "ok" {
		t.Fatal(got)
	}
	refSave(a, "productspec", 1, `{"product":"IF","multiplier":"301","tick":"0.20000001","tradeunit":"元/点/手"}`, 200)
	if x := probe(s); x["品种规格"].State != "review" || x["保证金与手续费"] != got["保证金与手续费"] {
		t.Fatal(x)
	}
	bad := s
	bad.Account = "931003"
	if x := probe(bad); x["一手买开试算"].State != "blocked" {
		t.Fatal(x)
	}
	bad = s
	bad.Trader = "T99"
	if x := probe(bad); len(x) != 1 || x["交易账户"].State != "blocked" {
		t.Fatal(x)
	}
	bad = s
	bad.At = "2026-12-25T10:00:00Z"
	if x := probe(bad); x["交易日与时段"].State != "blocked" || x["一手买开试算"].State != "review" {
		t.Fatal(x)
	}
	bad = s
	bad.Contract = "ZZ9999"
	if x := probe(bad); x["合约"].State != "blocked" {
		t.Fatal(x)
	}
	bad = s
	bad.Price = "0"
	a.call("POST", path, bulkBody(t, bad), 400)
	refSave(a, "productsession", 0, `{"market":"CFFEX","product":"IF","day":"2026-12-25","slot":"AM","arrangement":"closed","openat":"","closeat":""}`, 200)
	if x := probe(s); x["交易日与时段"].State != "blocked" {
		t.Fatal(x)
	}
	if w := a.call("POST", "mandates/check", bulkBody(t, q.mandateProbe), 200); !strings.Contains(w.Body.String(), "品种在指定时刻") {
		t.Fatal(w.Body)
	}
	var count int
	if err := f.db.QueryRow(t.Context(), "SELECT count(*) FROM manager_trader_sessions").Scan(&count); err != nil || count != 0 {
		t.Fatal(count, err)
	}
}

// Exercise the same verified history used by the settlement report after two
// corrections. The browser must link to the prior trade day, not today's.
func verifyOpeningHistory(t *testing.T, db *pgxpool.Pool, b portfolioBinding, previous, day string) {
	t.Helper()
	err := pgx.BeginTxFunc(t.Context(), db, pgx.TxOptions{AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var report openingReport
		q := familyOrder{mandateProbe: mandateProbe{Day: day, Account: b.Account, Contract: b.Contract}}
		if e := report.settlement(t.Context(), tx, q, marketClockResult{Market: b.Market, Previous: &previous}, true); e != nil {
			return e
		}
		last := report.Items[len(report.Items)-1]
		if report.Previous != previous || last.State != "ok" || !strings.Contains(last.Detail, "第 3 版") {
			t.Fatal(report)
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
}

func TestPreopenFX(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	const day = "2027-01-15"
	_, err := db.Exec(ctx, `INSERT INTO manager_ops_fx(base,quote,day,rate,basis) VALUES
 ('USD','CNY','2027-01-14',6.9,'settlement'),
 ('USD','CNY','2027-01-15',7.2,'realtime'),
 ('CNY','USD','2027-01-15',0.14,'settlement')`)
	if err != nil {
		t.Fatal(err)
	}
	check := func(state string) {
		t.Helper()
		var report openingReport
		err := pgx.BeginTxFunc(ctx, db, pgx.TxOptions{AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error { return report.fx(ctx, tx, "USD", day) })
		if err != nil || len(report.Items) != 1 || report.Items[0].State != state || state == "ok" && !strings.Contains(report.Items[0].Detail, "7.12345678") {
			t.Fatal(err, report)
		}
	}
	check("review")
	if _, err = db.Exec(ctx, `INSERT INTO manager_ops_fx(base,quote,day,rate,basis) VALUES('USD','CNY',$1::date,7.12345678,'settlement')`, day); err != nil {
		t.Fatal(err)
	}
	check("ok")
}

func TestPreopenFXFreshness(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	_, err := db.Exec(ctx, `INSERT INTO manager_ops_fx(base,quote,day,rate,basis,version) VALUES
 ('EUR','CNY','2027-01-11',6,'settlement',1),
 ('EUR','CNY','2027-01-12',7,'settlement',3),
 ('EUR','CNY','2027-01-14',8,'legacy',1),
 ('EUR','CNY','2027-01-16',9,'settlement',5)`)
	if err != nil {
		t.Fatal(err)
	}
	check := func(day, state, detail string) {
		t.Helper()
		var report openingReport
		err := pgx.BeginTxFunc(ctx, db, pgx.TxOptions{AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error { return report.fx(ctx, tx, "EUR", day) })
		if err != nil || len(report.Items) != 1 || report.Items[0].State != state || !strings.Contains(report.Items[0].Detail, detail) {
			t.Fatal(err, report)
		}
	}
	check("2027-01-10", "review", "缺少当日")
	check("2027-01-15", "review", "最近记录 2027-01-12 · 版本 3，未沿用")
	check("2027-01-16", "ok", "版本 5")
	for _, rate := range []string{"NaN", "0.000000001", "10000000000"} {
		if _, err = db.Exec(ctx, `UPDATE manager_ops_fx SET rate=$1::text::numeric WHERE base='EUR' AND quote='CNY' AND day='2027-01-16' AND basis='settlement'`, rate); err != nil {
			t.Fatal(err)
		}
		check("2027-01-16", "review", "数值异常")
	}
}
