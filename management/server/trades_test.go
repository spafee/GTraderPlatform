package main

import (
	"encoding/json"
	"strings"
	"testing"
)

type tradeSample struct {
	Account                  string
	AsOf                     string
	Orders, Fills, Positions []map[string]string
}

func (s *clientFixture) trades(id string) tradeSample {
	s.t.Helper()
	response := s.call("GET", "trades?account="+id, "", 200)
	var sample tradeSample
	if err := json.Unmarshal(response.Body.Bytes(), &sample); err != nil {
		s.t.Fatal(err)
	}
	if sample.Account != id || sample.AsOf != "2026-12-25T15:00:00+08:00" || sample.Orders == nil || sample.Fills == nil || sample.Positions == nil {
		s.t.Fatalf("unexpected trade scope or missing arrays: %+v", sample)
	}
	return sample
}

func TestTradingSample(t *testing.T) {
	s := clientFixture{t: t, r: testRouter(t, testDB(t))}
	s.call("GET", "trades?account=8001001", "", 401)
	s.signIn("viewer")
	s.call("GET", "trades", "", 400)
	s.call("GET", "trades?account=8001001&account=8001002", "", 400)
	s.call("GET", "trades?account=9999999", "", 404)
	seen := map[string]bool{}
	for _, account := range s.list("sort=id&dir=asc").Items {
		sample := s.trades(account.ID)
		if account.ID == "8001012" {
			if len(sample.Orders)+len(sample.Fills)+len(sample.Positions) != 0 {
				t.Fatal("no fixtures for inactive account")
			}
			continue
		}
		if len(sample.Orders) != 2 || len(sample.Fills) != 3 || len(sample.Positions) != 1 {
			t.Fatalf("bad sample size: %+v", sample)
		}
		later, earlier := sample.Orders[0], sample.Orders[1]
		if later["status"] != "部分成交已撤余量" || later["quantity"] != "2" || later["filled"] != "1" || later["canceled"] != "1" ||
			earlier["quantity"] != "3" || earlier["filled"] != "3" || earlier["canceled"] != "0" || later["time"] <= earlier["time"] {
			t.Fatalf("incorrect order aggregation: %v", sample.Orders)
		}
		for _, set := range [][]map[string]string{sample.Orders, sample.Fills} {
			for _, row := range set {
				id := row["id"]
				if seen[id] || !strings.Contains(id, account.ID) || row["market"] != "CFFEX" || row["contract"] != "IF2701" || row["side"] != "买开" {
					t.Fatalf("unexpected scope or duplicate event %v", row)
				}
				seen[id] = true
			}
		}
		if sample.Fills[0]["orderId"] != later["id"] || sample.Fills[1]["orderId"] != earlier["id"] || sample.Fills[2]["orderId"] != earlier["id"] {
			t.Fatal("fills point to wrong order")
		}
		pos := sample.Positions[0]
		if pos["quantity"] != "4" || pos["side"] != "多" || pos["market"] != "CFFEX" || pos["contract"] != "IF2701" {
			t.Fatalf("unexpected position: %v", pos)
		}
		// 2 x 4142.0 + 1 x 4142.2 + 1 x 4142.4; one canceled lot is excluded.
		if account.ID == "8001001" && pos["avgPrice"] != "4142.15" {
			t.Fatalf("weighted price = %s", pos["avgPrice"])
		}
	}
	s.signIn("admin")
	s.call("POST", "accounts", `{"id":"80010010","name":"未交易","group":"自营交易","status":"正常","marginRate":"14","openRate":"0.003","closeRate":"0.003","todayRate":"0.03","reason":"新增账户"}`, 200)
	if a := s.trades("80010010"); len(a.Orders)+len(a.Fills)+len(a.Positions) != 0 {
		t.Fatal("new account inherited sample data")
	}
}
