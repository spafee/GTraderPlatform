package main

import (
	"encoding/json"
	"testing"
)

// Keep IDs as strings at the HTTP boundary without sorting those strings.
// All rows belong to the disposable schema created by fixtureReportAdmin.
func TestNumericHistoryOrder(t *testing.T) {
	db, c := fixtureReportAdmin(t)
	ctx := t.Context()
	_, err := db.Exec(ctx, `INSERT INTO manager_monitor_alerts(id,code,severity,summary,version) OVERRIDING SYSTEM VALUE
 SELECT i,'test-'||i,'warning','测试',1 FROM generate_series(9,10) i;
 INSERT INTO manager_platform(day,requested_by,reason) VALUES('2026-12-24','admin','历史排序');
 INSERT INTO manager_release_statements(day,market,account_id,generation,cutoff,receipt,revision,currency,opening,equity,available,margin,fee,contract,lots,price_ticks,body)
 VALUES('2026-12-24','SIMX','8001012',1,1,'test',1,'USD',100,99,98,1,1,'TEST',1,1,'{}');
 INSERT INTO manager_roll_plans(id,day,next_day,basis,proposer,reason,reviewed_at,reviewer,state)
 SELECT i,'2026-12-24','2026-12-25','{}','admin','历史排序',now(),'other','rejected' FROM generate_series(9,10) i`)
	if err != nil {
		t.Fatal(err)
	}
	_, err = db.Exec(ctx, `INSERT INTO manager_report_plans(id,owner_name,name,query) OVERRIDING SYSTEM VALUE
 SELECT i,'admin','方案'||i,$1 FROM generate_series(9,10) i`, reportTestQuery(reportKinds[1]))
	if err != nil {
		t.Fatal(err)
	}
	table := opsTables["category"]
	_, err = db.Exec(ctx, `INSERT INTO manager_audit(id,username,action,target,reason,before_value)
 SELECT i,'admin',$1,$2,'历史排序','{"fields":{"code":"INDEX","name":"股指"},"version":1}' FROM generate_series(9,10) i`, "修改"+table.label, table.target(map[string]string{"code": "INDEX"}))
	if err != nil {
		t.Fatal(err)
	}
	for _, path := range []string{"monitor?size=1", "rollover?market=SIMX&size=1", "ops/category/versions?code=INDEX&size=1", "reports/plans"} {
		var out struct{ Items []struct{ ID string } }
		res := c.call("GET", path, "", 200)
		if err := json.Unmarshal(res.Body.Bytes(), &out); err != nil || len(out.Items) == 0 || out.Items[0].ID != "10" {
			t.Errorf("%s latest %v err=%v", path, out.Items, err)
		}
		if path != "reports/plans" {
			out.Items = nil
			next := c.call("GET", path+"&page=2", "", 200)
			if err := json.Unmarshal(next.Body.Bytes(), &out); err != nil || len(out.Items) != 1 || out.Items[0].ID != "9" {
				t.Errorf("%s second %v err=%v", path, out.Items, err)
			}
		} else if len(out.Items) != 2 || out.Items[1].ID != "9" {
			t.Errorf("plan order %v", out.Items)
		}
	}
}
