package main

import (
	"encoding/json"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

func readAudit(t *testing.T, s *clientFixture, filter string, n int) []auditEntry {
	t.Helper()
	w := s.call("GET", "audit?"+filter, "", 200)
	var response struct {
		Items []auditEntry
		Total int
	}
	if err := json.Unmarshal(w.Body.Bytes(), &response); err != nil || len(response.Items) != n || response.Total != n {
		t.Fatalf("unexpected audit count for %q: total %d, items %d, want %d; %v", filter, response.Total, len(response.Items), n, err)
	}
	return response.Items
}

func TestAuditExtraRequestAndOutcomes(t *testing.T) {
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	req := httptest.NewRequest("POST", "/api/login?unused=sample-sensitive", strings.NewReader(`{"username":"viewer","password":"sample-sensitive"}`))
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("X-GTrader-Request", "1")
	req.Header.Set("User-Agent", "Chrome/123 sample-sensitive")
	req.Header.Set("X-Request-ID", "sample-sensitive")
	w := httptest.NewRecorder()
	s.r.ServeHTTP(w, req)
	id := w.Header().Get("X-Request-ID")
	if w.Code != 401 || id == "" || id == "sample-sensitive" {
		t.Fatal("failed login must receive a server-generated request ID")
	}
	s.signIn("viewer")
	s.call("PUT", "accounts/8001001", `{}`, 403)
	s.call("GET", "audit?result=all", "", 403)
	s.signIn("admin")
	readAudit(t, &s, "", 2)
	readAudit(t, &s, "result=all", 5)
	event := readAudit(t, &s, "result=rejected&requestId="+id, 1)[0]
	if event.Result != "rejected" || event.Action != "登录" || event.Username != "未认证" || event.Route != "POST /api/login" ||
		event.RequestID != id || !strings.Contains(event.Terminal, "Chrome") || !strings.Contains(event.Reason, "401") {
		t.Fatal("missing rejected login metadata")
	}
	denied := readAudit(t, &s, "result=rejected&username=viewer&action=修改账户&target=8001001", 1)[0]
	if denied.Route != "PUT /api/accounts/:id" || denied.RequestID == "" || denied.RequestID == id {
		t.Fatal("expected a separate request with a safe route template")
	}
	committed := readAudit(t, &s, "username=admin&action=登录&target=管理端", 1)[0]
	if committed.Result != "success" || committed.Route != "POST /api/login" || committed.RequestID == "" {
		t.Fatal("successful event lacks correlation metadata")
	}
	readAudit(t, &s, "q="+committed.RequestID, 1)
	var leaked bool
	if err := db.QueryRow(t.Context(), `SELECT EXISTS (SELECT FROM manager_audit a WHERE row_to_json(a)::text LIKE '%sample-sensitive%')`).Scan(&leaked); err != nil || leaked {
		t.Fatalf("audit unexpectedly contains raw input: %v", err)
	}
	r := gin.New()
	r.POST("/api/example/:id", auditContext(db), func(c *gin.Context) { fail(c, 500, "sample-sensitive") })
	mock := clientFixture{t: t, r: r}
	mock.call("POST", "example/sample-sensitive", "{}", 500)
	failed := readAudit(t, &s, "result=failed", 1)[0]
	if failed.Route != "POST /api/example/:id" || failed.Target != "/api/example/:id" || !strings.Contains(failed.Reason, "500") || strings.Contains(failed.Reason, "sample-sensitive") {
		t.Fatal("failed operation logged request data or lacked error status")
	}
}

func TestAuditExtraDates(t *testing.T) {
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	_, err := db.Exec(t.Context(), `INSERT INTO manager_audit(at,username,action,target,reason) VALUES
        ('2026-02-28 15:59:59.999999Z','sample','修改账户','123456','前日'),
        ('2026-02-28 16:00:00Z','sample','修改账户','123456','当日开始'),
        ('2026-03-01 15:59:59.999999Z','sample','修改账户','123456','当日结束'),
        ('2026-03-01 16:00:00Z','sample','修改账户','123456','次日')`)
	if err != nil {
		t.Fatal(err)
	}
	if err = initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	rows := readAudit(t, &s, "username=sample&from=2026-03-01&to=2026-03-01", 2)
	if rows[0].Reason != "当日结束" || rows[1].Reason != "当日开始" || rows[0].RequestID != "" {
		t.Fatal("dates must include one complete Beijing day without inventing legacy request identifiers")
	}
	readAudit(t, &s, "username=sample&from=2026-03-01", 3)
	readAudit(t, &s, "username=sample&to=2026-03-01", 3)
	for _, q := range []string{"from=2026-02-29", "to=20261201", "from=2026-03-02&to=2026-03-01", "result=unknown", "username=bad%0Aname"} {
		s.call("GET", "audit?"+q, "", 400)
	}
}

func TestAuditExtraSensitiveFields(t *testing.T) {
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("admin")
	obj := gin.H{
		"members": []any{
			gin.H{"name": "订单核对", "PasswordHash": "sample-sensitive", "access_TOken": "sample-sensitive"},
			gin.H{"newField": "0.00000001", "session-id": "sample-sensitive", "凭据密钥": "sample-sensitive"},
		},
		"settings": json.RawMessage(`{"number":9007199254740993,"API_KEY":"sample-sensitive","seCreT":"sample-sensitive"}`),
	}
	err := pgx.BeginFunc(t.Context(), db, func(tx pgx.Tx) error {
		return audit(t.Context(), tx, "admin", "测试修改", "分组", "token=sample-sensitive", obj, obj)
	})
	if err != nil {
		t.Fatal(err)
	}
	var raw string
	if err = db.QueryRow(t.Context(), `SELECT row_to_json(a)::text FROM manager_audit a WHERE action='测试修改'`).Scan(&raw); err != nil || strings.Contains(raw, "sample-sensitive") {
		t.Fatalf("stored audit must exclude secrets: %v", err)
	}
	row := readAudit(t, &s, "action=测试修改", 1)[0]
	for _, v := range []json.RawMessage{row.Before, row.After} {
		if strings.Contains(string(v), "sample-sensitive") || !strings.Contains(string(v), "9007199254740993") || !strings.Contains(string(v), "0.00000001") || !strings.Contains(string(v), "订单核对") {
			t.Fatal("redaction lost business data or retained credentials")
		}
	}
	_, err = db.Exec(t.Context(), `INSERT INTO manager_audit(username,action,target,reason,after_value)
        VALUES('admin','旧记录','角色','Bearer sample-sensitive','{"password":"sample-sensitive","name":"财务复核"}')`)
	if err != nil {
		t.Fatal(err)
	}
	old := s.call("GET", "audit?action=旧记录", "", 200).Body.String()
	if strings.Contains(old, "sample-sensitive") || strings.Contains(old, "password") || !strings.Contains(old, "财务复核") {
		t.Fatal("legacy sensitive fields must not reach the browser")
	}
}
