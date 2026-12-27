package main

import (
	"encoding/json"
	"net/url"
	"strings"
	"testing"
)

var riskTestScope = riskScope{Source: "simulation", Day: "2026-12-25", Scope: "account", Target: "8001001", Currency: "CNY"}

func riskRead(t *testing.T, c *clientFixture, q riskScope, status int) (riskSnapshot, []riskCase) {
	t.Helper()
	path := "risk/watch?" + url.Values{"source": {q.Source}, "day": {q.Day}, "scope": {q.Scope}, "target": {q.Target}, "currency": {q.Currency}}.Encode()
	result := c.call("GET", path, "", status)
	if status != 200 {
		return riskSnapshot{}, nil
	}
	var response struct {
		Snapshot riskSnapshot
		Items    []riskCase
	}
	if err := json.Unmarshal(result.Body.Bytes(), &response); err != nil || response.Snapshot.Revision == "" {
		t.Fatalf("bad watch %v %.180s", err, result.Body)
	}
	return response.Snapshot, response.Items
}

func riskSubmit(t *testing.T, c *clientFixture, snap riskSnapshot, request riskAction, status int) string {
	t.Helper()
	input := struct {
		riskScope
		riskAction
		Revision string `json:"revision"`
		Reason   string `json:"reason"`
	}{snap.riskScope, request, snap.Revision, "离线观察"}
	r := c.call("POST", "risk/cases", bulkBody(t, input), status)
	if status != 200 {
		return ""
	}
	var response struct{ ID string }
	if err := json.Unmarshal(r.Body.Bytes(), &response); err != nil || response.ID == "" {
		t.Fatalf("proposal failed: %s", r.Body)
	}
	return response.ID
}

func riskDecision(t *testing.T, c *clientFixture, q riskScope, id, decision string, status int) {
	t.Helper()
	body := struct {
		riskScope
		Reason   string `json:"reason"`
		Decision string `json:"decision"`
	}{q, "核对管理建议", decision}
	r := c.call("POST", "risk/cases/"+id+"/review", bulkBody(t, body), status)
	if status == 200 && (!strings.Contains(r.Body.String(), `"publishStatus":"frozen"`) || !strings.Contains(r.Body.String(), `"receiptStatus":"unavailable"`)) {
		t.Fatal("unexpected publish or receipt state")
	}
}
func TestRiskMetrics(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	q := riskTestScope
	s, _ := riskRead(t, &c, q, 200)
	if s.Complete || s.TradeGap != "" || len(s.Positions) != 2 || len(s.Members) != 1 || s.Members[0].Cutoff != "1000" {
		t.Fatalf("sample scope %+v", s.Members)
	}
	for key, want := range map[string]string{"position": "6", "net": "4", "side": "4", "quantity": "4", "orders": "1", "cancels": "1", "ratio": "16.66666667", "pending": "1", "abnormal": "1", "symbol": "66.66666667", "market": "100", "intraday": "8000.00", "drawdown": "20000.00", "equity": "2863950.24", "occupied": "937820.00"} {
		if m := s.metric(key); m == nil || m.Value != want {
			t.Errorf("%s want %s got %+v", key, want, m)
		}
	}
	if s.metric("drawdown").Value == "" || s.metric("notional").Value == "" {
		t.Fatal("missing covered metrics")
	}
	q.Currency = "USD"
	other, _ := riskRead(t, &c, q, 200)
	if other.metric("equity").Value != "1000.00" || other.metric("notional").Value != "" || other.metric("drawdown").Value != "" {
		t.Fatal("mixed currencies")
	}
	q = riskTestScope
	q.Source = "platform"
	platform, _ := riskRead(t, &c, q, 200)
	if platform.metric("equity").Value != "" || platform.metric("position").Value != "" || platform.Complete {
		t.Fatal("borrowed a simulation feed")
	}
	q = riskTestScope
	q.Scope, q.Target = "group", "自营交易"
	group, _ := riskRead(t, &c, q, 200)
	if len(group.Members) != 3 || group.metric("position").Value != "" || group.metric("intraday").Value != "" || group.metric("drawdown").Value != "" || group.metric("equity").Value == "" || group.TradeGap == "" {
		t.Fatal("partial trade rows used for group totals")
	}
	q.Currency = "USD"
	group, _ = riskRead(t, &c, q, 200)
	if group.metric("equity").Value != "" {
		t.Fatal("missing member currency became zero")
	}
}

func riskReviewer(t *testing.T, c *clientFixture, liquidate bool) clientFixture {
	t.Helper()
	perms := []string{"accounts.read", "funds.read", "trades.read", "risk.read", "review"}
	if liquidate {
		perms = append(perms, "risk.liquidate")
	}
	user := "riskreview"
	c.call("POST", "access/roles", bulkBody(t, map[string]any{"name": "风险复核", "permissions": perms, "reason": "角色"}), 200)
	c.call("POST", "access/groups", `{"name":"风险复核组","role":"风险复核","accounts":["8001001"],"reason":"授权"}`, 200)
	c.call("POST", "access/users", bulkBody(t, map[string]any{"username": user, "group": "风险复核组", "password": "RiskReview-Demo987", "enabled": true, "reason": "用户"}), 200)
	checker := clientFixture{t: t, r: c.r}
	resp := checker.call("POST", "login", bulkBody(t, map[string]any{"username": user, "password": "RiskReview-Demo987"}), 200)
	checker.cookie = resp.Result().Cookies()[0]
	return checker
}

func TestRiskApprovalAndScope(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	checker := riskReviewer(t, &c, false)
	q := riskTestScope
	snap, _ := riskRead(t, &c, q, 200)
	action := riskAction{Kind: "limit", Metric: "quantity", Threshold: "3"}
	riskSubmit(t, &checker, snap, action, 403)
	id := riskSubmit(t, &c, snap, action, 200)
	riskSubmit(t, &c, snap, action, 409)
	riskDecision(t, &c, q, id, "approved", 403)
	before, items := riskRead(t, &checker, q, 200)
	if before.metric("quantity").Limit != "" || len(items) != 1 || items[0].Kind != "limit" {
		t.Fatal("pending proposal applied or invisible")
	}
	riskDecision(t, &checker, q, id, "approved", 200)
	riskDecision(t, &checker, q, id, "approved", 409)
	after, items := riskRead(t, &checker, q, 200)
	if m := after.metric("quantity"); m.Version != 1 || m.Breach == nil || !*m.Breach || items[0].PublishStatus != "frozen" || items[0].ReceiptStatus != "unavailable" {
		t.Fatal("comparison or independent states incorrect")
	}
	riskSubmit(t, &c, snap, action, 409)
	riskSubmit(t, &c, after, action, 409)
	action.Version = 1
	action.Threshold = "4"
	id = riskSubmit(t, &c, after, action, 200)
	riskDecision(t, &checker, q, id, "approved", 200)
	current, _ := riskRead(t, &c, q, 200)
	if m := current.metric("quantity"); m.Version != 2 || m.Breach == nil || *m.Breach {
		t.Fatal("equality or revision incorrect")
	}
	close := riskAction{Kind: "liquidate", Side: "多", Contract: "IF2701", Lots: 5}
	riskSubmit(t, &c, current, close, 400)
	close.Lots = 1
	id = riskSubmit(t, &c, current, close, 200)
	riskDecision(t, &checker, q, id, "approved", 403)
	q.Target = "8001002"
	riskRead(t, &checker, q, 404)
	q.Scope, q.Target = "group", "自营交易"
	riskRead(t, &checker, q, 403)
}

func TestRiskLiquidationIsOnlyAReviewedSuggestion(t *testing.T) {
	db := testDB(t)
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	reviewer := riskReviewer(t, &admin, true)
	q := riskTestScope
	observation, _ := riskRead(t, &admin, q, 200)
	if len(observation.Marks) != 6 {
		t.Fatal("missing mark evidence")
	}
	suggestion := riskAction{Kind: "liquidate", Contract: "IF2701", Side: "多", Lots: 2}
	id := riskSubmit(t, &admin, observation, suggestion, 200)
	riskDecision(t, &reviewer, q, id, "approved", 200)
	current, history := riskRead(t, &reviewer, q, 200)
	if len(history) != 1 || history[0].State != "approved" || history[0].PublishStatus != "frozen" || history[0].ReceiptStatus != "unavailable" || current.Revision != observation.Revision || current.metric("pending").Value != "1" {
		t.Fatal("approval changed an observed risk fact or released a pending order")
	}
	next := riskSubmit(t, &admin, current, riskAction{Kind: "freeze"}, 200)
	if _, err := db.Exec(t.Context(), `DELETE FROM manager_risk_marks WHERE account_id='8001001' AND observed_at='2026-12-25 15:00:00+08'`); err != nil {
		t.Fatal(err)
	}
	incomplete, _ := riskRead(t, &reviewer, q, 200)
	if incomplete.metric("drawdown").Value != "" || incomplete.metric("intraday").Value != "" || len(incomplete.Marks) != 0 {
		t.Fatal("used a truncated intraday series")
	}
	riskDecision(t, &reviewer, q, next, "approved", 409)
	riskDecision(t, &reviewer, q, next, "rejected", 200)
	if _, err := db.Exec(t.Context(), `UPDATE manager_accounts SET level='主账户' WHERE id='8001001';
 UPDATE manager_accounts SET level='子账户',parent_id='8001001' WHERE id='8001005'`); err != nil {
		t.Fatal(err)
	}
	q.Scope = "family"
	family, _ := riskRead(t, &admin, q, 200)
	if len(family.Members) != 2 || family.metric("equity").Value != "4149550.89" || family.metric("position").Value != "" {
		t.Fatal("wrong family membership or missing data policy")
	}
	riskRead(t, &reviewer, q, 404)
}
