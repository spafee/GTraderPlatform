package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestNativePortfolio(t *testing.T) {
	db := verifiedBusinessDB(t)
	client := clientFixture{t: t, r: testRouter(t, db)}
	client.signIn("admin")
	const path = "accounts?portfolio=run"
	var page struct {
		Revision string
		Items    []portfolioProof
		Summary  summary
		Total    int
		Trend    []snapshot
	}
	raw := client.call("GET", path+"&size=1&sort=id&dir=asc", "", 200).Body.String()
	if err := json.Unmarshal([]byte(raw), &page); err != nil || page.Total != 2 || len(page.Items) != 1 || len(page.Trend) != 4 || page.Items[0].ID != "10" || page.Items[0].Term != "4" || page.Items[0].Equity != "999999999999840" || page.Summary.Equity != "1999999999999680" || page.Summary.PnL != "-320" || strings.Contains(raw, "CNY") || strings.Contains(raw, "\"version\"") {
		t.Fatal(raw)
	}
	for _, pt := range page.Trend {
		if pt.Equity != page.Summary.Equity {
			t.Fatal(pt)
		}
	}
	for _, sort := range []string{"status", "risk", "equity", "available", "margin", "pnl", "fee", "name", "group"} {
		body := client.call("GET", path+"&days=0&id=11&sort="+sort, "", 200).Body.String()
		if !strings.Contains(body, `"total":1`) || !strings.Contains(body, `"id":"11"`) {
			t.Fatal(body)
		}
	}
	if body := client.call("GET", path+"&alert=true", "", 200).Body.String(); !strings.Contains(body, `"total":0`) {
		t.Fatal(body)
	}
	client.call("GET", "accounts?id=10", "", 400)
	if body := client.call("GET", "accounts", "", 200).Body.String(); !strings.Contains(body, `"total":0`) {
		t.Fatal(body)
	}
	csv := client.call("GET", "accounts/export?portfolio=run&q=11&revision="+page.Revision, "", 200).Body.String()
	if strings.Contains(csv, "CNY") || !strings.Contains(csv, "原始最小单位") || !strings.Contains(csv, "999999999999840") || strings.Count(csv, "\n") != 2 {
		t.Fatal(csv)
	}
	client.call("GET", "accounts/export?portfolio=run&revision=stale", "", 409)
	client.signIn("viewer")
	client.call("GET", path, "", 200)
	if _, err := db.Exec(t.Context(), "UPDATE manager_v2_checks SET frozen=true WHERE run='business'"); err != nil {
		t.Fatal(err)
	}
	client.call("GET", path, "", 409)
}
