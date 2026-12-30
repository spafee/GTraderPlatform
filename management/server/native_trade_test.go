package main

import (
	"encoding/json"
	"testing"
)

func TestNativeTrades(t *testing.T) {
	db := verifiedBusinessDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	type result struct {
		Items   []nativeTradeRow
		Total   int
		Source  string
		Summary tradingSummary
	}
	read := func(path string) result {
		t.Helper()
		var v result
		body := c.call("GET", "trading/"+path, "", 200).Body.Bytes()
		if json.Unmarshal(body, &v) != nil || v.Source != "run" {
			t.Fatal(string(body))
		}
		return v
	}
	for _, role := range []string{"admin", "viewer"} {
		c.signIn(role)
		for kind := range tradeStatusChoices {
			got := read(kind + "?source=run&account=10")
			if (kind != "changes" && kind != "cancels") && got.Total == 0 {
				t.Fatal(kind)
			}
			for _, item := range got.Items {
				if item.Term == "" || item.Account != "10" || item.Day != runtimeDay || item.At != "" {
					t.Fatal(item)
				}
			}
		}
		position := read("positions?source=run&account=10&status=matched").Items[0]
		details := read("details?source=run&account=10&term=" + position.Term + "&contract=" + position.Contract + "&market=" + position.Market)
		if details.Summary.Quantity != position.Quantity || position.AvgPrice == "" {
			t.Fatal(position, details.Summary)
		}
		first := read("orders?source=run&size=1").Items[0]
		if first.OrderID == "" || first.Quantity == "" || first.Price == "" {
			t.Fatal(first)
		}
		events := read("events?source=run&term=" + first.Term + "&order=" + first.OrderID + "&account=" + first.Account)
		if events.Total == 0 || events.Items[0].Status != "submitted" {
			t.Fatal(events)
		}
		if read("orders?source=run&account=8001001").Total != 0 {
			t.Fatal("management identity leaked")
		}
		c.call("GET", "trading/orders?source=run&group=foo", "", 400)
		c.call("GET", "trading/orders?source=run&account=10&account=11", "", 400)
		c.call("GET", "trading/orders?source=platform&account=10", "", 400)
	}

	c.signIn("admin")
	c.call("POST", "access/roles", `{"name":"核对岗","permissions":["accounts.read","funds.read","trades.read","monitor.read","review"],"version":0,"reason":"建立角色"}`, 200)
	c.call("POST", "access/groups", `{"name":"团队一","role":"核对岗","allAccounts":true,"groups":[],"accounts":[],"version":0,"reason":"分配范围"}`, 200)
	c.call("POST", "access/users", `{"username":"operator01","password":"`+accessPassword+`","group":"团队一","enabled":true,"version":0,"reason":"新增用户"}`, 200)
	op := clientFixture{t: t, r: c.r}
	signInOperator(&op, accessPassword)
	op.call("GET", "trading/orders?source=run&account=10", "", 403)
	if _, err := db.Exec(t.Context(), "UPDATE manager_v2_checks SET captured_at=captured_at+interval '1 second'"); err != nil {
		t.Fatal(err)
	}
	c.call("GET", "trading/orders?source=run", "", 409)
}
