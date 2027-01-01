package main

import (
	"encoding/json"
	"strings"
	"testing"

	"github.com/gin-gonic/gin"
)

func accessFixture(t *testing.T) (clientFixture, clientFixture) {
	t.Helper()
	r := testRouter(t, testDB(t))
	admin := clientFixture{t: t, r: r}
	admin.signIn("admin")
	admin.call("POST", "access/roles", `{"name":"核对岗","permissions":["accounts.read","trades.read"],"version":0,"reason":"建立角色"}`, 200)
	admin.call("POST", "access/groups", `{"name":"团队一","role":"核对岗","allAccounts":false,"groups":["自营交易"],"accounts":["8001002"],"version":0,"reason":"分配范围"}`, 200)
	admin.call("POST", "access/users", `{"username":"operator01","password":"`+accessPassword+`","group":"团队一","enabled":true,"version":0,"reason":"新增用户"}`, 200)
	return admin, clientFixture{t: t, r: r}
}

const accessPassword = "Operator-Example123"

func (s *clientFixture) signInWith(name, password string) {
	s.t.Helper()
	w := s.call("POST", "login", bulkBody(s.t, gin.H{"username": name, "password": password}), 200)
	s.cookie = w.Result().Cookies()[0]
}

func (s *clientFixture) firstLogin(name, password string) {
	s.t.Helper()
	s.signInWith(name, password)
	s.call("POST", "password", bulkBody(s.t, gin.H{"currentPassword": password, "newPassword": password + "-changed"}), 200)
	s.signInWith(name, password+"-changed")
}

func signInOperator(s *clientFixture, password string) {
	s.t.Helper()
	s.firstLogin("operator01", password)
}

func TestAccessScopeAndRevocation(t *testing.T) {
	admin, user := accessFixture(t)
	viewer := clientFixture{t: t, r: admin.r}
	viewer.signIn("viewer")
	viewer.call("GET", "access", "", 403)
	signInOperator(&user, accessPassword)
	w := user.call("GET", "me", "", 200)
	var p principal
	if err := json.Unmarshal(w.Body.Bytes(), &p); err != nil || p.Role != "operator" || p.Username != "operator01" || p.AllAccounts ||
		len(p.Groups) != 1 || p.Groups[0] != "自营交易" || len(p.Accounts) != 1 || p.Accounts[0] != "8001002" ||
		!p.Can("trades.read") || p.Can("accounts.write") || p.Can("audit.read") {
		t.Fatalf("unexpected operator permissions %+v", p)
	}
	user.call("GET", "access", "", 403)
	user.call("POST", "access/revoke", `{"username":"viewer","reason":"无权"}`, 403)
	admin.call("POST", "access/revoke", `{"username":"admin","reason":"本人"}`, 400)
	admin.call("POST", "access/revoke", `{"username":"viewer","reason":"重新登录"}`, 200)
	viewer.call("GET", "me", "", 401)
	admin.call("PUT", "access/roles", `{"name":"核对岗","permissions":["accounts.read"],"version":1,"reason":"收回交易查询"}`, 200)
	user.call("GET", "me", "", 401)
	user.signInWith("operator01", accessPassword+"-changed")
	admin.call("PUT", "access/groups", `{"name":"团队一","role":"核对岗","allAccounts":false,"groups":[],"accounts":["8001002"],"version":1,"reason":"调整范围"}`, 200)
	user.call("GET", "me", "", 401)
	user.signInWith("operator01", accessPassword+"-changed")
	other := clientFixture{t: t, r: admin.r}
	other.signInWith("operator01", accessPassword+"-changed")
	admin.call("POST", "access/revoke", `{"username":"operator01","reason":"强制下线"}`, 200)
	other.call("GET", "me", "", 401)
	user.call("GET", "me", "", 401)
	user.signInWith("operator01", accessPassword+"-changed")
	admin.call("PUT", "access/users", `{"username":"operator01","group":"团队一","enabled":true,"password":"New-Example123","version":3,"reason":"密码重置"}`, 200)
	user.call("GET", "me", "", 401)
	user.call("POST", "login", `{"username":"operator01","password":"`+accessPassword+`"}`, 401)
	signInOperator(&user, "New-Example123")
	admin.call("PUT", "access/users", `{"username":"operator01","group":"团队一","enabled":false,"version":5,"reason":"停用"}`, 200)
	user.call("GET", "me", "", 401)
	user.call("POST", "login", `{"username":"operator01","password":"New-Example123"}`, 401)
	for _, url := range []string{"access", "audit?size=100"} {
		b := admin.call("GET", url, "", 200).Body.String()
		if strings.Contains(b, accessPassword) || strings.Contains(b, "New-Example123") || strings.Contains(b, "password_hash") || strings.Contains(b, "$2a$") || strings.Contains(b, admin.cookie.Value) {
			t.Fatal("sensitive session or credential data in " + url)
		}
	}
}

func TestAccessValidation(t *testing.T) {
	admin, user := accessFixture(t)
	signInOperator(&user, accessPassword)
	admin.call("POST", "access/roles", `{"name":"无权限","permissions":["accounts.export"],"reason":"缺少查询"}`, 400)
	admin.call("POST", "access/roles", `{"name":"未知","permissions":["admin"],"reason":"非法授权"}`, 400)
	admin.call("POST", "access/roles", `{"name":"核对岗","permissions":["accounts.read"],"reason":"重复"}`, 409)
	admin.call("PUT", "access/roles", `{"name":"核对岗","permissions":["accounts.read"],"version":2,"reason":"过期"}`, 409)
	admin.call("POST", "access/groups", `{"name":"范围","role":"核对岗","accounts":["9999999"],"reason":"无效"}`, 400)
	admin.call("POST", "access/groups", `{"name":"范围","role":"核对岗","allAccounts":true,"groups":["自营交易"],"reason":"冲突"}`, 400)
	admin.call("POST", "access/groups", `{"name":"范围","role":"核对岗","reason":"空范围"}`, 400)
	admin.call("PUT", "access/roles", `{"name":"核对岗","permissions":["audit.read"],"version":1,"reason":"组内越权"}`, 400)
	admin.call("POST", "access/roles", `{"name":"审计","permissions":["audit.read"],"reason":"审计"}`, 200)
	admin.call("PUT", "access/groups", `{"name":"团队一","role":"审计","groups":["自营交易"],"version":1,"reason":"需全量"}`, 400)
	admin.call("POST", "access/users", `{"username":"viewer","password":"`+accessPassword+`","group":"团队一","enabled":true,"reason":"保留账号"}`, 400)
	admin.call("PUT", "access/users", `{"username":"operator01","password":"alllettersonly","group":"团队一","enabled":true,"version":1,"reason":"不合规范"}`, 400)
	user.call("GET", "me", "", 200)
}

func TestAccessAllScopeAndRoleUpdate(t *testing.T) {
	admin, user := accessFixture(t)
	admin.call("POST", "access/roles", `{"name":"系统维护员","permissions":["system.write"],"reason":"缺少基础资料权限"}`, 400)
	admin.call("POST", "access/roles", `{"name":"系统维护员","permissions":["system.write","reference.read","audit.read"],"reason":"授权维护"}`, 200)
	admin.call("POST", "access/groups", `{"name":"运维","role":"系统维护员","allAccounts":true,"reason":"全局资料"}`, 200)
	admin.call("PUT", "access/users", `{"username":"operator01","group":"运维","enabled":true,"version":1,"reason":"调岗"}`, 200)
	signInOperator(&user, accessPassword)
	var p principal
	if err := json.Unmarshal(user.call("GET", "me", "", 200).Body.Bytes(), &p); err != nil || !p.AllAccounts || !p.Can("audit.read") || !p.Can("system.write") || p.Can("accounts.read") || p.Role != "operator" {
		t.Fatalf("unexpected effective permissions %+v", p)
	}
	user.call("GET", "access", "", 403)
	user.call("GET", "audit", "", 200)
	admin.call("PUT", "access/roles", `{"name":"核对岗","permissions":["accounts.read"],"version":1,"reason":"调整其他岗位"}`, 200)
	user.call("GET", "me", "", 200)
	var data struct{ Sessions []sessionInfo }
	if err := json.Unmarshal(admin.call("GET", "access", "", 200).Body.Bytes(), &data); err != nil || len(data.Sessions) != 2 {
		t.Fatal("expected two sessions")
	}
	for _, entry := range data.Sessions {
		if entry.Current != (entry.Username == "admin") || entry.ExpiresAt.Sub(entry.StartedAt) != lifetime {
			t.Fatal("invalid session details")
		}
	}
}

func TestAccessRechecksPersistedVersions(t *testing.T) {
	db := testDB(t)
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	admin.call("POST", "access/roles", `{"name":"自营","permissions":["accounts.read"],"reason":"初始"}`, 200)
	admin.call("POST", "access/groups", `{"name":"自营","role":"自营","groups":["自营交易"],"reason":"初始"}`, 200)
	admin.call("POST", "access/users", `{"username":"operator01","group":"自营","enabled":true,"password":"`+accessPassword+`","reason":"初始"}`, 200)
	// Independent session map, same PostgreSQL schema.
	user := clientFixture{t: t, r: testRouter(t, db)}
	signInOperator(&user, accessPassword)
	admin.call("PUT", "access/roles", `{"name":"自营","permissions":["accounts.read","accounts.write"],"version":1,"reason":"提权"}`, 200)
	user.call("GET", "me", "", 401)
}

func TestSharedSessionsAcrossReplicas(t *testing.T) {
	db := testDB(t)
	left, right := testRouter(t, db), testRouter(t, db)
	admin := clientFixture{t: t, r: left}
	admin.signIn("admin")
	user := clientFixture{t: t, r: right}
	user.signIn("viewer")
	copyOnFirst := user
	copyOnFirst.r = left
	copyOnFirst.call("GET", "me", "", 200)
	var data struct{ Sessions []sessionInfo }
	raw := admin.call("GET", "access", "", 200).Body
	if err := json.Unmarshal(raw.Bytes(), &data); err != nil || len(data.Sessions) != 2 || strings.Contains(raw.String(), user.cookie.Value) {
		t.Fatal("global session list")
	}
	admin.call("POST", "access/revoke", `{"username":"viewer","reason":"跨实例复核"}`, 200)
	user.call("GET", "me", "", 401)
	copyOnFirst.call("GET", "me", "", 401)
	user.signIn("viewer")
	copyOnFirst.cookie = user.cookie
	copyOnFirst.call("POST", "logout", "", 200)
	user.call("GET", "me", "", 401)
	if _, err := db.Exec(t.Context(), "UPDATE manager_sessions SET started_at=now()-interval '9 hours',expires_at=now()-interval '1 hour'"); err != nil {
		t.Fatal(err)
	}
	admin.call("GET", "me", "", 401)
}

func TestAccessDepartment(t *testing.T) {
	admin, user := accessFixture(t)
	signInOperator(&user, accessPassword)
	before := user.call("GET", "me", "", 200).Body.String()
	const path = "access/department"
	const body = `{"username":"operator01","department":"结算部","version":0,"reason":"入职登记"}`
	user.call("PUT", path, body, 403)
	admin.call("PUT", path, strings.Replace(body, "operator01", "admin", 1), 400)
	admin.call("PUT", path, strings.Replace(body, "结算部", strings.Repeat("甲", 41), 1), 400)
	admin.call("PUT", path, body, 200)
	admin.call("PUT", path, body, 409)
	check := func(name string, v int) {
		t.Helper()
		var view struct {
			Users []struct {
				Username, Department string
				DepartmentVersion    int
			}
		}
		if err := json.Unmarshal(admin.call("GET", "access", "", 200).Body.Bytes(), &view); err != nil {
			t.Fatal(err)
		}
		for _, u := range view.Users {
			if u.Username == "operator01" && u.Department == name && u.DepartmentVersion == v {
				return
			}
		}
		t.Fatal("missing department", name, v)
	}
	check("结算部", 1)
	admin.call("PUT", path, `{"username":"operator01","version":1,"reason":"漏填部门"}`, 400)
	admin.call("PUT", path, `{"username":"operator01","department":"交易部","version":1,"reason":"部门调动"}`, 200)
	check("交易部", 2)
	admin.call("PUT", path, `{"username":"operator01","department":"","version":2,"reason":"取消归属"}`, 200)
	check("", 3)
	if got := user.call("GET", "me", "", 200).Body.String(); got != before {
		t.Fatal("department changed grants")
	}
	log := admin.call("GET", "audit?size=100", "", 200).Body.String()
	for _, key := range []string{"部门调动", "结算部", "交易部", "取消归属"} {
		if !strings.Contains(log, key) {
			t.Fatal("missing audit", key)
		}
	}
}
