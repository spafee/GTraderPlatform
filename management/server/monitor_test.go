package main

import (
	"encoding/json"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5/pgxpool"
)

func monitorTick(t *testing.T, db *pgxpool.Pool) {
	t.Helper()
	if err := runMonitor(t.Context(), db); err != nil {
		t.Fatal(err)
	}
}

func TestMonitorSamplingAndAccess(t *testing.T) {
	db, c, r := policyUsers(t)
	w := r.call("GET", "monitor", "", 200)
	if strings.Contains(w.Body.String(), "账面冻结") || strings.Contains(w.Body.String(), "样本委托") || !strings.Contains(w.Body.String(), "尚未采样") {
		t.Fatal(w.Body)
	}
	r.call("GET", "monitor/accounts", "", 403)
	accounts := c.call("GET", "monitor/accounts?q=8001001", "", 200)
	if !strings.Contains(accounts.Body.String(), `"terminals":2`) || !strings.Contains(accounts.Body.String(), `"total":1`) {
		t.Fatal(accounts.Body)
	}
	cfg := policyDefault("management")
	cfg["retainDays"] = "1"
	cfg["currency"] = "USD"
	p := policyCreate(t, &c, "management", 0, cfg, 0, 200)
	policyReview(t, &r, p, "approved", 200)
	if _, err := db.Exec(t.Context(), `INSERT INTO manager_monitor_samples VALUES(now()-interval '2 days',1000,0);
 INSERT INTO manager_monitor_alerts(code,severity,summary,version,opened_at,closed_at)
 VALUES('old','warning','旧告警',0,now()-interval '3 days',now()-interval '2 days');
 INSERT INTO manager_platform(day,requested_by,reason) VALUES('2026-12-25','admin','核对未决')`); err != nil {
		t.Fatal(err)
	}
	monitorTick(t, db)
	monitorTick(t, db)
	var count int
	if err := db.QueryRow(t.Context(), "SELECT count(*) FROM manager_monitor_samples").Scan(&count); err != nil || count != 2 {
		t.Fatal(count, err)
	}
	w = c.call("GET", "monitor", "", 200)
	var result struct {
		Snapshot monitorSnapshot
		Items    []monitorIncident
	}
	if err := json.Unmarshal(w.Body.Bytes(), &result); err != nil || result.Snapshot.Version != 1 || result.Snapshot.Heartbeat == nil || !strings.Contains(w.Body.String(), " USD") || strings.Contains(w.Body.String(), "旧告警") {
		t.Fatalf("bad monitor %v %s", err, w.Body)
	}
	open := 0
	for _, i := range result.Items {
		if i.Code == "platform" && i.ClosedAt == nil {
			open++
		}
	}
	if open != 1 {
		t.Fatal("duplicate or missing alert", result.Items)
	}
	if err := db.QueryRow(t.Context(), "SELECT count(*) FROM manager_audit WHERE action='复核参数版本'").Scan(&count); err != nil || count != 1 {
		t.Fatal("audit changed")
	}
	c.call("GET", "monitor?status=invalid", "", 400)
}
func TestMonitorVerifiedReceipt(t *testing.T) {
	if !useOfflineFixture(t) {
		t.Skip("requires independent simulator")
	}
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	seedRelease(t, &c, tradeDay)
	monitorTick(t, db)
	response := c.call("GET", "monitor", "", 200).Body.String()
	if !strings.Contains(response, "已确认 · 回执") || !strings.Contains(response, "0 条 · 截止") {
		t.Fatal(response)
	}
	if _, err := db.Exec(t.Context(), "UPDATE manager_trade_order_facts SET status='pending' WHERE source='platform'"); err != nil {
		t.Fatal(err)
	}
	monitorTick(t, db)
	response = c.call("GET", "monitor?status=open", "", 200).Body.String()
	if strings.Contains(response, "已确认 · 回执") || !strings.Contains(response, "未通过核验") {
		t.Fatal(response)
	}
}
