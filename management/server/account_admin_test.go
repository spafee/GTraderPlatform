package main

import (
	"encoding/json"
	"fmt"
	"net/http/httptest"
	"strings"
	"testing"
)

func adminAccounts(t *testing.T) clientFixture {
	t.Helper()
	s := clientFixture{t: t, r: testRouter(t, testDB(t))}
	s.signIn("admin")
	return s
}

func profileFor(s *clientFixture, id string) accountProfile {
	s.t.Helper()
	var p accountProfile
	w := s.call("GET", "accounts/"+id+"/profile", "", 200)
	if err := json.Unmarshal(w.Body.Bytes(), &p); err != nil || p.Account.ID != id || p.Terminals == nil || p.Events == nil ||
		p.Bindings.Counters == nil || p.Bindings.Traders == nil || p.Bindings.Funds == nil {
		s.t.Fatalf("invalid profile %v %+v", err, p)
	}
	return p
}

func openProfile(s *clientFixture, id, group, level, parent string, status int) {
	s.t.Helper()
	body := fmt.Sprintf(`{"id":%q,"name":"开户测试","group":%q,"status":"正常","level":%q,"parent":%q,"type":"测试",
        "marginRate":"16","openRate":"0.2","closeRate":"0","todayRate":"0.31","reason":"资料测试"}`, id, group, level, parent)
	s.call("POST", "accounts", body, status)
}

func updateProfile(s *clientFixture, row account, status int) {
	s.t.Helper()
	req := accountInput{settings: row.settings, Level: row.Level, Type: row.Type, Reason: "状态调整"}
	if !row.ParentHidden {
		req.Parent = &row.Parent
	}
	b, err := json.Marshal(req)
	if err != nil {
		s.t.Fatal(err)
	}
	s.call("PUT", "accounts/"+row.ID, string(b), status)
}

func TestAccountDirectoryAndTemplateSnapshot(t *testing.T) {
	s := adminAccounts(t)
	const parent = `{"name":"试验机构","kind":"机构","parent":"","version":0,"reason":"组织新增"}`
	const group = `{"name":"试验小组","kind":"交易团队","parent":"试验机构","version":0,"reason":"团队新增"}`
	s.call("POST", "account-groups", group, 400)
	s.call("POST", "account-groups", parent, 200)
	s.call("POST", "account-groups", parent, 409)
	s.call("POST", "account-groups", group, 200)
	s.call("PUT", "account-groups", `{"name":"试验机构","kind":"机构","parent":"试验小组","version":1,"reason":"避免闭环"}`, 400)
	s.call("PUT", "account-groups", strings.Replace(group, "0", "2", 1), 409)
	s.call("PUT", "account-groups", strings.NewReplacer("0", "1", "交易团队", "部门").Replace(group), 200)
	const template = `{"name":"模拟模板","level":"交易账户","type":"测试","status":"只读","version":0,
        "marginRate":"18","openRate":"0.000002","closeRate":"0","todayRate":"0.01","reason":"模板测试"}`
	s.call("POST", "account-templates", strings.Replace(template, "0.000002", "0.0000001", 1), 400)
	s.call("POST", "account-templates", template, 200)
	const batch = `{"template":"模拟模板","templateVersion":1,"items":[
        {"id":"912301","name":"测试甲","group":"试验小组","parent":""},{"id":"912302","name":"测试乙","group":"试验小组","parent":""}],"reason":"开立两户"}`
	s.call("POST", "accounts/batch", strings.Replace(batch, "912302", "912301", 1), 409)
	if s.list("group=试验小组").Total != 0 {
		t.Fatal("partial batch")
	}
	readAudit(t, &s, "action=模板开户", 0)
	s.call("POST", "accounts/batch", batch, 200)
	s.call("PUT", "account-templates", strings.NewReplacer(`"version":0`, `"version":1`, `"18"`, `"22"`).Replace(template), 200)
	s.call("POST", "accounts/batch", batch, 409)
	rows := s.list("group=试验小组&level=交易账户&type=测试&status=只读")
	if rows.Total != 2 || rows.Items[0].Purpose != "交易账户" || rows.Items[0].Level != "独立账户" || rows.Items[0].Template != "模拟模板" || rows.Items[0].TemplateVersion != 1 || rows.Items[0].MarginRate != "18.000000" {
		t.Fatal("template snapshot or filters incorrect")
	}
	if s.list("group=试验小组&level=资金账户").Total != 0 {
		t.Fatal("invalid hierarchy filter")
	}
	s.call("GET", "accounts?type=未知", "", 400)
	var directory struct {
		Groups    []accountGroup
		Templates []accountTemplate
		CanManage bool
	}
	if err := json.Unmarshal(s.call("GET", "account-directory", "", 200).Body.Bytes(), &directory); err != nil || !directory.CanManage ||
		len(directory.Groups) != 6 || len(directory.Templates) != 1 || directory.Templates[0].MarginRate != "22.000000" {
		t.Fatalf("directory %+v (%v)", directory, err)
	}
	p := profileFor(&s, "912301")
	if len(p.Events) != 0 || len(p.Terminals) != 0 {
		t.Fatal("invented login history for a new account")
	}
	const copy = `{"source":"8001001","sourceVersion":1,"version":1,"reason":"模拟参数复制"}`
	s.call("POST", "accounts/912301/copy", strings.Replace(copy, `"sourceVersion":1`, `"sourceVersion":2`, 1), 409)
	s.call("POST", "accounts/912301/copy", copy, 200)
	s.call("POST", "accounts/912301/copy", copy, 409)
	got := profileFor(&s, "912301").Account
	if got.Version != 2 || got.MarginRate != "14.000000" || got.Status != "只读" || got.Type != "测试" || got.Name != "测试甲" || got.Equity != "0.00" || got.TemplateVersion != 1 {
		t.Fatalf("copy crossed draft boundary %+v", got)
	}
}

func TestAccountLifecycleAndBindings(t *testing.T) {
	s := adminAccounts(t)
	const group = "自营交易"
	openProfile(&s, "914441", "不存在的组", "主账户", "", 400)
	openProfile(&s, "914441", group, "主账户", "", 200)
	openProfile(&s, "914442", "资产管理", "子账户", "914441", 400)
	openProfile(&s, "914442", group, "子账户", "914441", 200)
	openProfile(&s, "914443", group, "资金账户", "", 200)
	openProfile(&s, "914444", group, "资金账户", "", 200)
	openProfile(&s, "914445", "资产管理", "资金账户", "", 200)
	parent := profileFor(&s, "914441").Account
	parent.Level = "资金账户"
	updateProfile(&s, parent, 400)
	child := profileFor(&s, "914442").Account
	child.Group = "资产管理"
	updateProfile(&s, child, 400)
	const links = `{"version":1,"traders":["T1","T2"],"funds":["914443","914444"],"counters":[
        {"counter":"LAB","external":"A"},{"counter":"LAB","external":"B"}],"reason":"多重账户关系"}`
	const path = "accounts/914442/bindings"
	for _, invalid := range []string{"914441", "914443", "914445", "914442", "999999"} {
		s.call("PUT", path, strings.Replace(links, "914444", invalid, 1), 400)
	}
	s.call("PUT", path, links, 200)
	s.call("PUT", path, links, 409)
	p := profileFor(&s, "914442")
	if len(p.Bindings.Traders) != 2 || len(p.Bindings.Counters) != 2 || len(p.Bindings.Funds) != 2 || p.Account.Version != 2 {
		t.Fatalf("bindings %+v", p)
	}
	f := profileFor(&s, "914443").Account
	f.Group = "量化策略"
	updateProfile(&s, f, 400)
	f.Group = group
	f.Status = "已销户"
	updateProfile(&s, f, 400)
	f.Status = "已停用"
	updateProfile(&s, f, 200)
	f.Version++
	f.Status = "正常"
	updateProfile(&s, f, 400)
	f.Status = "已销户"
	updateProfile(&s, f, 400)
	s.call("PUT", path, `{"version":2,"traders":[],"funds":[],"counters":[],"reason":"解除关联"}`, 200)
	updateProfile(&s, f, 200)
	f.Version++
	f.Status = "已冻结"
	updateProfile(&s, f, 400)
	s.call("PUT", "accounts/914443/bindings", strings.Replace(links, "\"version\":1", "\"version\":3", 1), 400)
	s.call("POST", "accounts/914444/copy", `{"source":"914443","sourceVersion":3,"version":1,"reason":"已关闭来源"}`, 400)
	if profileFor(&s, "914443").Account.Status != "已销户" {
		t.Fatal("closed account reopened")
	}
}

func TestAccountTerminalsAndFreeze(t *testing.T) {
	db := testDB(t)
	s := clientFixture{t: t, r: testRouter(t, db)}
	s.signIn("viewer")
	const url = "accounts/8001001/terminals"
	const remove = `{"terminal":"SIM-01","action":"revoke","version":1,"reason":"模拟登出"}`
	s.call("POST", url, remove, 403)
	s.signIn("admin")
	p := profileFor(&s, "8001001")
	if len(p.Terminals) != 2 || !p.Terminals[0].Online || len(p.Events) != 3 {
		t.Fatalf("missing offline fixture %+v", p)
	}
	s.call("POST", url, remove, 200)
	s.call("POST", url, remove, 409)
	s.call("POST", url, strings.Replace(remove, "version\":1", "version\":2", 1), 400)
	s.call("POST", url, `{"terminal":"SIM-01","action":"disable","version":2,"reason":"禁用终端"}`, 200)
	s.call("POST", url, `{"terminal":"SIM-01","action":"enable","version":3,"reason":"恢复终端"}`, 200)
	if err := initialize(t.Context(), db); err != nil {
		t.Fatal(err)
	}
	p = profileFor(&s, "8001001")
	if len(p.Events) != 6 || p.Terminals[0].Online || !p.Terminals[0].Enabled || p.Account.Version != 4 {
		t.Fatalf("terminal reset on restart %+v", p)
	}
	p = profileFor(&s, "8001002")
	p.Account.Status = "已冻结"
	updateProfile(&s, p.Account, 200)
	p = profileFor(&s, "8001002")
	if p.Terminals[0].Online || len(p.Events) != 4 {
		t.Fatal("freezing did not end active terminal")
	}
	p.Account.Status = "已停用"
	updateProfile(&s, p.Account, 200)
	p.Account.Version++
	p.Account.Status = "已销户"
	updateProfile(&s, p.Account, 400)
	p.Account.Status = "已冻结"
	updateProfile(&s, p.Account, 200)
}

func TestAccountDynamicGrantAndHiddenRelations(t *testing.T) {
	admin, user := accessFixture(t)
	admin.call("POST", "account-groups", `{"name":"独立小组","kind":"交易团队","parent":"自营交易","version":0,"reason":"独立权限范围"}`, 200)
	const g = "独立小组"
	openProfile(&admin, "916661", g, "主账户", "", 200)
	openProfile(&admin, "916662", g, "子账户", "916661", 200)
	openProfile(&admin, "916663", g, "资金账户", "", 200)
	const bindings = `{"version":1,"traders":[],"funds":["916663"],"counters":[],"reason":"管理员建立关系"}`
	admin.call("PUT", "accounts/916662/bindings", bindings, 200)
	admin.call("PUT", "access/roles", `{"name":"核对岗","permissions":["accounts.read","accounts.write"],"version":1,"reason":"账户管理"}`, 200)
	signInOperator(&user, accessPassword)
	user.call("GET", "accounts/916662/profile", "", 404)
	const grant = `{"name":"团队一","role":"核对岗","groups":[],"accounts":["916662"],"version":1,"reason":"授权单户"}`
	admin.call("PUT", "access/groups", strings.Replace(grant, `"groups":[]`, `"groups":["未知分组"]`, 1), 400)
	admin.call("PUT", "access/groups", grant, 200)
	user.call("GET", "me", "", 401)
	user.signInWith("operator01", accessPassword+"-changed")
	user.call("POST", "account-groups", "{}", 403)
	p := profileFor(&user, "916662")
	page := user.list("id=916662")
	if len(p.Bindings.Funds) > 0 || !p.BindingsLocked || !p.Account.ParentHidden || p.Account.Parent != "" || page.Items[0].Parent != "" || !page.Items[0].ParentHidden {
		t.Fatal("out-of-scope links visible")
	}
	p.Account.Name = "更新单户资料"
	updateProfile(&user, p.Account, 200)
	if profileFor(&admin, "916662").Account.Parent != "916661" {
		t.Fatal("hidden parent removed")
	}
	user.call("PUT", "accounts/916662/bindings", `{"version":3,"traders":[],"funds":[],"counters":[],"reason":"不能覆盖"}`, 403)
	user.call("POST", "accounts/916662/copy", `{"version":3,"source":"916663","sourceVersion":1,"reason":"越权复制"}`, 404)
	admin.call("PUT", "access/groups", `{"name":"团队一","role":"核对岗","groups":["独立小组"],"accounts":[],"version":2,"reason":"授权整组"}`, 200)
	user.signInWith("operator01", accessPassword+"-changed")
	p = profileFor(&user, "916662")
	if p.BindingsLocked || p.Account.Parent != "916661" || len(p.Bindings.Funds) != 1 || user.list("group=独立小组").Total != 3 {
		t.Fatal("group grant not applied")
	}
	openProfile(&user, "916664", g, "交易账户", "", 200)
	openProfile(&user, "916665", "自营交易", "交易账户", "", 403)
}

func TestAccountConcurrentBindingAndClosure(t *testing.T) {
	s := adminAccounts(t)
	openProfile(&s, "917771", "自营交易", "资金账户", "", 200)
	openProfile(&s, "917772", "自营交易", "交易账户", "", 200)
	amount := profileFor(&s, "917771").Account
	amount.Status = "已停用"
	updateProfile(&s, amount, 200)
	amount.Version++
	amount.Status = "已销户"
	payload, err := json.Marshal(accountInput{settings: amount.settings, Reason: "并发销户"})
	if err != nil {
		t.Fatal(err)
	}
	start := make(chan struct{})
	codes := make(chan int, 2)
	send := func(path, body string) {
		req := httptest.NewRequest("PUT", "/api/accounts/"+path, strings.NewReader(body))
		req.AddCookie(s.cookie)
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("X-GTrader-Request", "1")
		w := httptest.NewRecorder()
		<-start
		s.r.ServeHTTP(w, req)
		codes <- w.Code
	}
	go send("917771", string(payload))
	go send("917772/bindings", `{"traders":[],"funds":["917771"],"counters":[],"version":1,"reason":"并发绑定"}`)
	close(start)
	a, b := <-codes, <-codes
	if !(a == 200 && b == 400 || b == 200 && a == 400) {
		t.Fatalf("expected one accepted and one rejected change, got %d, %d", a, b)
	}
	fund, client := profileFor(&s, "917771"), profileFor(&s, "917772")
	if (fund.Account.Status == "已销户") != (len(client.Bindings.Funds) == 0) {
		t.Fatal("invalid combination of binding and closure")
	}
}

func TestAccountRelationshipAndPurpose(t *testing.T) {
	s := adminAccounts(t)
	const body = `{"id":"918101","name":"组合账户","group":"自营交易","status":"正常","level":"主账户","purpose":"资金账户","type":"测试","marginRate":"16","openRate":"0","closeRate":"0","todayRate":"0","reason":"组合建档"}`
	s.call("POST", "accounts", strings.Replace(body, "资金账户", "主账户", 1), 400)
	s.call("POST", "accounts", body, 200)
	child := strings.NewReplacer("918101", "918102", `"主账户"`, `"子账户","parent":"918101"`, "资金账户", "交易账户").Replace(body)
	s.call("POST", "accounts", child, 200)
	const tpl = `{"name":"子户模板","level":"子账户","purpose":"资金账户","type":"测试","status":"只读","version":0,"marginRate":"15","openRate":"0","closeRate":"0","todayRate":"0","reason":"组合模板"}`
	s.call("POST", "account-templates", tpl, 200)
	s.call("PUT", "account-templates", strings.NewReplacer(`"version":0`, `"version":1`, `"purpose":"资金账户",`, "").Replace(tpl), 200)
	s.call("POST", "accounts/batch", `{"template":"子户模板","templateVersion":2,"items":[{"id":"918103","name":"组合子户","group":"自营交易","parent":"918101"}],"reason":"按模板开立子户"}`, 200)
	if a := profileFor(&s, "918103").Account; a.Level != "子账户" || a.Purpose != "资金账户" || a.Parent != "918101" {
		t.Fatal("template lost classification")
	}
	s.call("GET", "accounts?purpose=主账户", "", 400)
	if s.list("id=918102&level=子账户&purpose=交易账户").Total != 1 || s.list("id=918102&purpose=资金账户").Total != 0 {
		t.Fatal("relationship and purpose filters must intersect")
	}
	s.call("PUT", "accounts/918102/bindings", `{"version":1,"traders":[],"counters":[],"funds":["918101"],"reason":"绑定主户"}`, 200)
	edit := strings.Replace(body, `"reason"`, `"version":1,"reason"`, 1)
	s.call("PUT", "accounts/918101", strings.Replace(edit, "资金账户", "交易账户", 1), 400)
	s.call("PUT", "accounts/918102/bindings", `{"version":2,"traders":[],"counters":[],"funds":[],"reason":"解除绑定"}`, 200)
	s.call("PUT", "accounts/918101", strings.Replace(edit, "资金账户", "交易账户", 1), 200)
	if profileFor(&s, "918102").Account.Parent != "918101" || s.list("id=918101&level=主账户&purpose=交易账户").Total != 1 {
		t.Fatal("changing purpose lost family relationship")
	}
}

func TestAccountClassificationUpgrade(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	// Recreate the v6 classification columns inside this test's disposable schema.
	_, err := db.Exec(ctx, `
 ALTER TABLE manager_accounts DROP COLUMN purpose, DROP CONSTRAINT manager_accounts_level_check;
 UPDATE manager_accounts SET level='交易账户';
 UPDATE manager_accounts SET level='主账户' WHERE id='8001001';
 UPDATE manager_accounts SET level='子账户',parent_id='8001001' WHERE id='8001005';
 UPDATE manager_accounts SET level='资金账户' WHERE id='8001010';
 ALTER TABLE manager_accounts ADD CHECK(level IN ('主账户','子账户','交易账户','资金账户')), ALTER COLUMN level SET DEFAULT '交易账户';
 ALTER TABLE manager_account_templates DROP COLUMN purpose, DROP CONSTRAINT manager_account_templates_level_check,
 ADD CHECK(level IN ('主账户','子账户','交易账户','资金账户'));
 INSERT INTO manager_account_templates(name,level,account_type,status,margin_rate,open_rate,close_rate,today_rate)
 VALUES('旧模板','资金账户','测试','正常',1,0,0,0);
 UPDATE manager_installation SET version=6;`)
	if err != nil {
		t.Fatal(err)
	}
	for range 2 {
		if err = initialize(ctx, db); err != nil {
			t.Fatal(err)
		}
		var ok bool
		err = db.QueryRow(ctx, `SELECT
     EXISTS(SELECT FROM manager_accounts WHERE id='8001001' AND level='主账户' AND purpose='未设置') AND
     EXISTS(SELECT FROM manager_accounts WHERE id='8001005' AND level='子账户' AND purpose='未设置' AND parent_id='8001001') AND
     EXISTS(SELECT FROM manager_accounts WHERE id='8001010' AND level='独立账户' AND purpose='资金账户') AND
     EXISTS(SELECT FROM manager_accounts WHERE id='8001002' AND level='独立账户' AND purpose='交易账户') AND
     EXISTS(SELECT FROM manager_account_templates WHERE name='旧模板' AND level='独立账户' AND purpose='资金账户' AND version=1)`).Scan(&ok)
		if err != nil || !ok {
			t.Fatalf("upgrade lost classification: %v", err)
		}
	}
}
