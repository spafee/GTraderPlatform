package main

import (
	"encoding/json"
	"maps"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5/pgxpool"
)

func policyUsers(t *testing.T) (*pgxpool.Pool, clientFixture, clientFixture) {
	t.Helper()
	db := testDB(t)
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	admin.call("POST", "access/roles", `{"name":"参数审批岗","permissions":["monitor.read","review"],"reason":"复核测试"}`, 200)
	admin.call("POST", "access/groups", `{"name":"参数审批组","role":"参数审批岗","allAccounts":true,"reason":"复核测试"}`, 200)
	admin.call("POST", "access/users", `{"username":"policycheck","enabled":true,"password":"Policy-Test123","group":"参数审批组","reason":"复核测试"}`, 200)
	checker := clientFixture{t: t, r: admin.r}
	checker.cookie = checker.call("POST", "login", `{"username":"policycheck","password":"Policy-Test123"}`, 200).Result().Cookies()[0]
	return db, admin, checker
}

func policyCreate(t *testing.T, c *clientFixture, domain string, previous int64, cfg policyConfig, source int64, status int) policyVersion {
	t.Helper()
	in := map[string]any{"domain": domain, "action": "publish", "previous": previous, "reason": "提交审核"}
	if cfg != nil {
		in["config"] = cfg
	} else {
		in["action"] = "rollback"
		in["source"] = source
	}
	w := c.call("POST", "policy/versions", bulkBody(t, in), status)
	var item policyVersion
	if status == 200 {
		if json.Unmarshal(w.Body.Bytes(), &item) != nil || item.State != "pending" || item.ID == "" {
			t.Fatalf("proposal %s", w.Body)
		}
		item.Domain = domain
	}
	return item
}
func policyReview(t *testing.T, c *clientFixture, item policyVersion, decision string, status int) string {
	t.Helper()
	body := map[string]any{"domain": item.Domain, "version": item.Version, "decision": decision, "reason": "核对依据"}
	return c.call("POST", "policy/versions/"+item.ID+"/review", bulkBody(t, body), status).Body.String()
}
func TestPolicyVersionLifecycle(t *testing.T) {
	db, c, reviewer := policyUsers(t)
	cfg := policyDefault("management")
	cfg["retainDays"] = "5"
	policyCreate(t, &reviewer, "management", 0, cfg, 0, 403)
	first := policyCreate(t, &c, "management", 0, cfg, 0, 200)
	policyCreate(t, &c, "management", 0, cfg, 0, 409)
	c.call("GET", "policy/versions/"+first.ID+"/export", "", 409)
	policyReview(t, &c, first, "approved", 403)
	if !strings.Contains(policyReview(t, &reviewer, first, "approved", 200), "active") {
		t.Fatal("management did not apply")
	}
	policyReview(t, &reviewer, first, "approved", 409)
	policyCreate(t, &c, "management", 0, cfg, 0, 409)
	second := maps.Clone(cfg)
	second["retainDays"] = "60"
	v2 := policyCreate(t, &c, "management", 1, second, 0, 200)
	policyReview(t, &reviewer, v2, "approved", 200)
	rollback := policyCreate(t, &c, "management", 2, nil, first.Version, 200)
	if _, err := db.Exec(t.Context(), "UPDATE manager_policy_versions SET config='{}' WHERE state='pending'"); err == nil {
		t.Fatal("rewrote pending configuration")
	}
	policyReview(t, &reviewer, rollback, "approved", 200)
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	w := reviewer.call("GET", "policy?domain=management", "", 200)
	var out struct {
		Items   []policyVersion
		Current policyConfig
		Version int64
	}
	if json.Unmarshal(w.Body.Bytes(), &out) != nil || out.Version != 3 || !maps.Equal(out.Current, cfg) || len(out.Items) != 3 || out.Items[1].Effect != "archived" || out.Items[0].Action != "rollback" || !maps.Equal(out.Items[0].Before, second) {
		t.Fatalf("bad rollback %s", w.Body)
	}
	reviewer.call("GET", "policy/versions/"+first.ID+"/export", "", 403)
	reset := policyCreate(t, &c, "management", 3, nil, 0, 200)
	policyReview(t, &reviewer, reset, "rejected", 200)
	c.call("GET", "policy/versions/"+reset.ID+"/export", "", 409)
	policyCreate(t, &c, "management", 3, nil, 3, 400)
}
func TestPolicyOfflineAndValidation(t *testing.T) {
	db, c, r := policyUsers(t)
	cfg := policyDefault("connections")
	cfg["service"] = "http://unsafe"
	policyCreate(t, &c, "connections", 0, cfg, 0, 400)
	cfg["service"] = "SIM"
	cfg["password"] = "invalid"
	policyCreate(t, &c, "connections", 0, cfg, 0, 400)
	management := policyDefault("management")
	management["digits"] = "3"
	policyCreate(t, &c, "management", 0, management, 0, 409)
	for _, domain := range []string{"settlement", "risk", "connections", "trading"} {
		item := policyCreate(t, &c, domain, 0, policyDefault(domain), 0, 200)
		if !strings.Contains(policyReview(t, &r, item, "approved", 200), "offline") {
			t.Fatal("external policy applied")
		}
		w := c.call("GET", "policy/versions/"+item.ID+"/export", "", 200)
		if !strings.Contains(w.Body.String(), `"tradeReceipt":null`) || !strings.Contains(w.Body.String(), `"offlineOnly":true`) {
			t.Fatal(w.Body)
		}
	}
	var count int
	if err := db.QueryRow(t.Context(), "SELECT count(*) FROM manager_policy_versions WHERE effect='active'").Scan(&count); err != nil || count != 0 {
		t.Fatal(err, count)
	}
	c.call("GET", "policy?domain=unknown", "", 400)
}

func TestPolicyScopeAndLostAuthorization(t *testing.T) {
	_, c, r := policyUsers(t)
	c.call("POST", "access/roles", `{"name":"参数申请岗","permissions":["monitor.read","reference.read","system.write","accounts.read"],"reason":"配置岗位"}`, 200)
	c.call("POST", "access/groups", `{"name":"参数申请组","role":"参数申请岗","allAccounts":true,"reason":"配置岗位"}`, 200)
	c.call("POST", "access/users", `{"username":"proposer","password":"Example-Policy579","group":"参数申请组","enabled":true,"reason":"配置岗位"}`, 200)
	proposer := clientFixture{t: t, r: c.r}
	const login = `{"username":"proposer","password":"Example-Policy579"}`
	proposer.cookie = proposer.call("POST", "login", login, 200).Result().Cookies()[0]
	cfg := policyDefault("management")
	cfg["alerts"] = "仅紧急"
	p := policyCreate(t, &proposer, "management", 0, cfg, 0, 200)
	c.call("PUT", "access/groups", `{"name":"参数申请组","role":"参数申请岗","accounts":["8001001"],"allAccounts":false,"version":1,"reason":"收窄账户授权"}`, 200)
	policyReview(t, &r, p, "approved", 403)
	policyReview(t, &r, p, "rejected", 200)
	proposer.cookie = proposer.call("POST", "login", login, 200).Result().Cookies()[0]
	for _, path := range []string{"policy", "policy/versions/" + p.ID + "/export", "monitor", "monitor/accounts"} {
		proposer.call("GET", path, "", 403)
	}
	policyCreate(t, &proposer, "management", 0, cfg, 0, 403)
	w := r.call("GET", "policy?id="+p.ID, "", 200)
	if !strings.Contains(w.Body.String(), `"effect":"rejected"`) || !strings.Contains(w.Body.String(), `"version":0`) {
		t.Fatal(w.Body)
	}
}
