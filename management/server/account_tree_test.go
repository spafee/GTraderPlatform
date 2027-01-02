package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestAccountTree(t *testing.T) {
	db := testDB(t)
	if _, err := db.Exec(t.Context(), `UPDATE manager_accounts SET level='主账户' WHERE id IN ('8001001','8001006');
 UPDATE manager_accounts SET level='子账户',parent_id='8001001' WHERE id IN ('8001005','8001010');
 UPDATE manager_accounts SET level='子账户',parent_id='8001006' WHERE id='8001002'`); err != nil {
		t.Fatal(err)
	}
	admin := clientFixture{t: t, r: testRouter(t, db)}
	admin.signIn("admin")
	admin.call("POST", "access/roles", `{"name":"核对岗","permissions":["accounts.read"],"version":0,"reason":"建立角色"}`, 200)
	admin.call("POST", "access/groups", `{"name":"团队一","role":"核对岗","allAccounts":false,"groups":[],"accounts":["8001001","8001002","8001005"],"version":0,"reason":"部分可见"}`, 200)
	admin.call("POST", "access/users", `{"username":"operator01","password":"`+accessPassword+`","group":"团队一","enabled":true,"version":0,"reason":"新增用户"}`, 200)
	user := clientFixture{t: t, r: admin.r}
	signInOperator(&user, accessPassword)
	check := func(c *clientFixture, q string, ids string, children int, selectable, more bool) {
		t.Helper()
		raw := c.call("GET", "account-tree?"+q, "", 200).Body.String()
		var page struct {
			Items []struct {
				ID         string
				Children   int
				Selectable bool
			}
			More bool
		}
		if err := json.Unmarshal([]byte(raw), &page); err != nil {
			t.Fatal(err)
		}
		var got []string
		for _, i := range page.Items {
			got = append(got, i.ID)
		}
		if strings.Join(got, ",") != ids || page.More != more || len(got) > 0 && (page.Items[0].Children != children || page.Items[0].Selectable != selectable) || c == &user && (strings.Contains(raw, "8001006") || strings.Contains(raw, "8001010")) {
			t.Fatal(q, raw)
		}
	}
	check(&user, "", "8001001,8001002", 1, true, false)
	check(&user, "parent=8001006", "", 0, false, false)
	check(&user, "q=8001006", "", 0, false, false)
	check(&user, "q=二号", "8001001", 1, false, false)
	check(&user, "parent=8001001&q=二号", "8001005", 0, true, false)
	check(&admin, "parent=8001001&size=1", "8001005", 0, true, true)
	check(&admin, "parent=8001001&size=1&page=2", "8001010", 0, true, false)
	check(&admin, "parent=8001001&q=一号&exclude=8001005", "8001010", 0, true, false)
	check(&user, "level=主账户", "8001001", 0, true, false)
	check(&user, "level=主账户&exclude=8001001", "", 0, false, false)
	user.call("GET", "account-tree?parent=invalid", "", 400)
	user.call("GET", "account-tree?portfolio=run", "", 400)
}
