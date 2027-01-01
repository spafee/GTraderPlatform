package main

import (
	"strings"
	"testing"
)

func TestAccountView(t *testing.T) {
	admin, user := accessFixture(t)
	signInOperator(&user, accessPassword)
	const path = "account-view?view=accounts&source=management"
	const body = `{"version":0,"settings":{"columns":["name","id","fee","risk"],"sort":"fee","dir":"asc","size":10,"q":"8001001","group":"自营交易","status":"正常","alert":false}}`
	user.call("GET", path, "", 200)
	user.call("PUT", path, body, 200)
	user.call("PUT", path, body, 409)
	if s := user.call("GET", path, "", 200).Body.String(); !strings.Contains(s, "8001001") || !strings.Contains(s, `"version":1`) {
		t.Fatal(s)
	}
	if strings.Contains(admin.call("GET", path, "", 200).Body.String(), "8001001") {
		t.Fatal("shared between users")
	}
	if strings.Contains(user.call("GET", "account-view?view=stats&source=management", "", 200).Body.String(), "8001001") {
		t.Fatal("shared between pages")
	}
	user.call("GET", "account-view?view=accounts&source=run", "", 403)
	next := strings.Replace(body, `"version":0`, `"version":1`, 1)
	for _, pair := range [][2]string{{`"name","id"`, `"id","name"`}, {`"fee","risk"`, `"risk","risk"`}, {`"sort":"fee"`, `"sort":"group"`}, {"10,", "8,"}, {"正常", "不存在"}, {"asc", "other"}} {
		user.call("PUT", path, strings.Replace(next, pair[0], pair[1], 1), 400)
	}
	user.call("PUT", path, strings.Replace(next, "自营交易", "资产管理", 1), 403)
	admin.call("PUT", "access/groups", `{"name":"团队一","role":"核对岗","allAccounts":false,"groups":[],"accounts":["8001002"],"version":1,"reason":"收回整组"}`, 200)
	user.call("GET", path, "", 401)
	user.signInWith("operator01", accessPassword+"-changed")
	if s := user.call("GET", path, "", 200).Body.String(); strings.Contains(s, "8001001") || strings.Contains(s, "自营交易") {
		t.Fatal(s)
	}
	user.call("PUT", path, `{"version":1,"reset":true}`, 200)
	if s := user.call("GET", path, "", 200).Body.String(); !strings.Contains(s, `"version":2`) || !strings.Contains(s, `"settings":null`) {
		t.Fatal(s)
	}
}

func TestAccountViewSources(t *testing.T) {
	db := verifiedBusinessDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const path = "account-view?view=risk&source=run"
	const body = `{"version":0,"settings":{"columns":["name","id","risk","status"],"sort":"status","dir":"desc","size":50,"q":"10","alert":true}}`
	c.call("PUT", path, strings.Replace(body, `"alert":true`, `"alert":true,"status":"正常"`, 1), 400)
	c.call("PUT", path, body, 200)
	if s := c.call("GET", path, "", 200).Body.String(); !strings.Contains(s, `"alert":true`) {
		t.Fatal(s)
	}
	if s := c.call("GET", "account-view?view=risk&source=management", "", 200).Body.String(); !strings.Contains(s, `"settings":null`) {
		t.Fatal(s)
	}
}
