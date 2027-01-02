package main

import (
	"encoding/json"
	"net/http"
	"strings"
	"testing"
	"time"
)

func TestRiskDeskApproval(t *testing.T) {
	f, order := familyFixtureWithPolicy(t, strings.Replace(mandateFixturePolicy, `"deposit"`, `"deposit","sell","closeToday"`, 1))
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	a, b := &f.admin, &f.reviewer
	a.call("PUT", "access/roles", `{"name":"资金复核","permissions":["accounts.read","funds.read","mandates.read","rates.read","trades.read","risk.read","review"],"version":2,"reason":"风险复核"}`, 200)
	b.signInWith("operator01", accessPassword+"-changed")
	dsn := fixtureDSN(t, f.db)
	trade, stopTrader := splitProcess(t, dsn, "trader")
	defer stopTrader()
	client := clientFixture{t: t, r: trade, cookie: a.cookie}
	client.call("POST", "login", "{}", 404)
	client.call("GET", "me", "", 404)
	sign := approveSplitTrader(t, a, b, order.Account)
	var session struct{ Token, Book string }
	w := client.call("POST", "trader/login", sign(), 200)
	if json.Unmarshal(w.Body.Bytes(), &session) != nil || session.Token == "" || session.Book == "" {
		t.Fatal("missing session")
	}
	authorized := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		r.Header.Set("Authorization", "Bearer "+session.Token)
		r.Header.Set("X-Trading-Book", session.Book)
		r.Header.Set("X-Order-Request", r.URL.Query().Get("ref"))
		trade.ServeHTTP(w, r)
	})
	client.r = authorized
	send := func(ref string, q familyOrder, want string) {
		t.Helper()
		got := client.call("POST", "trader/simulate?ref="+ref, fundJSON(a, map[string]any{"orders": []familyOrder{q}}), 200)
		if !strings.Contains(got.Body.String(), want) {
			t.Fatal(got.Body.String())
		}
	}
	account := riskScope{"simulation", tradeDay, "account", order.Account, "CNY"}
	family := riskScope{"simulation", tradeDay, "family", "931001", "CNY"}
	propose := func(q riskScope, kind, restore string, status int) string {
		t.Helper()
		snap, _ := riskRead(t, a, q, 200)
		return riskSubmit(t, a, snap, riskAction{Kind: kind, Restore: restore}, status)
	}
	old := propose(account, "freeze", "", 200)
	riskDecision(t, b, account, old, "approved", 200)
	propose(account, "deskResume", old, 409)
	pause := propose(account, "deskPause", "", 200)
	riskDecision(t, a, account, pause, "approved", 403)
	send("first", order, `"remaining":"398800.00"`)
	riskDecision(t, b, account, pause, "approved", 200)
	send("blocked", order, "模拟风险限制 #"+pause)
	send("first", order, `"remaining":"398800.00"`)
	step := func(action string, n int, want string) {
		t.Helper()
		got := client.call("POST", "trader/orders", fundJSON(a, orderControl{Action: action, Request: "first", Row: 1, Filled: &n}), 200)
		if !strings.Contains(got.Body.String(), want) {
			t.Fatal(got.Body.String())
		}
	}
	step("query", 0, `"working":5`)
	step("cancel", 0, `"state":"pending"`)
	step("confirm", 2, `"remaining":"759520.00"`)
	group := propose(family, "deskCloseOnly", "", 200)
	riskDecision(t, b, family, group, "approved", 200)
	propose(account, "deskResume", group, 409)
	restore := propose(account, "deskResume", pause, 200)
	riskDecision(t, b, account, restore, "approved", 200)
	propose(account, "deskResume", pause, 409)
	send("stillblocked", order, "模拟风险限制 #"+group)
	release := propose(family, "deskResume", group, 200)
	riskDecision(t, b, family, release, "approved", 200)
	snap, _ := riskRead(t, a, account, 200)
	for _, bad := range []string{"0", "-1", "0.001", "1e4", "99999999999999999999"} {
		riskSubmit(t, a, snap, riskAction{Kind: "deskLoss", Threshold: bad}, 400)
	}
	loss := riskSubmit(t, a, snap, riskAction{Kind: "deskLoss", Threshold: "480.00"}, 200)
	riskDecision(t, b, account, loss, "approved", 200)
	send("limit", order, "触及亏损限额 480.00")
	view := client.call("GET", "mandates/trading-book?view=family&day="+tradeDay+"&account=931001&currency=CNY", "", 200)
	var monitor monitorFamily
	if json.Unmarshal(view.Body.Bytes(), &monitor) != nil || monitor.Settlements == nil || len(monitor.Settlements) != 0 {
		t.Fatal(view.Body)
	}
	// Paused, close-only and loss-limit rejections have a known currency
	// even though no fee or margin quote was needed. Replays count once.
	if len(monitor.Buckets) != 1 || monitor.Buckets[0].Currency != "CNY" ||
		monitor.Buckets[0].Orders != 4 || monitor.Buckets[0].Rejected != 3 {
		t.Fatalf("risk decisions lost their contract currency: %+v", monitor.Buckets)
	}
	found := false
	for _, m := range monitor.Members {
		if m["account"] == order.Account {
			found = m["confirmedNet"] == "-480.00" && m["lossLimit"] == "480.00" && m["lossCase"] == loss && m["lossWarning"] != nil && m["lossReached"] == true
		} else if m["lossCase"] != nil {
			t.Fatal("limit leaked", m)
		}
	}
	if !found {
		t.Fatal(monitor.Members)
	}
	closing := order
	closing.Direction, closing.Offset, closing.Lots = "sell", "closeToday", 1
	send("close-loss", closing, `"working":1`)
	for _, op := range []string{"cancel", "confirm"} {
		zero := 0
		client.call("POST", "trader/orders", fundJSON(a, orderControl{Action: op, Request: "close-loss", Row: 1, Filled: &zero}), 200)
	}
	lift := propose(account, "deskResume", loss, 200)
	riskDecision(t, b, account, lift, "approved", 200)
	send("limit", order, "触及亏损限额 480.00")
	send("next", order, `"remaining":"158320.00"`)
	for deadline := time.Now().Add(6 * time.Second); ; {
		_, one := riskRead(t, a, account, 200)
		_, all := riskRead(t, a, family, 200)
		got := map[string]string{}
		for _, c := range append(one, all...) {
			for _, m := range c.Desk {
				if m.Account != order.Account {
					if m.At != nil || m.Result != "" {
						t.Fatal("unverified account")
					}
					continue
				}
				if m.At != nil {
					if c.ID == restore && (m.Outcome != "rejected" || !strings.Contains(m.Reason, "模拟风险限制 #"+group)) {
						t.Fatal("restoring a single rule did not admit the order", m)
					}
					if c.ID == lift && (m.Outcome != "admitted" || m.Reason != "") {
						t.Fatal("wrong admission", m)
					}
					if c.ID == loss && (m.Outcome != "rejected" || !strings.Contains(m.Reason, "触及亏损限额")) {
						t.Fatal("missing loss evidence", m)
					}
					got[c.ID] = m.Result + "/" + m.Request + "/" + m.ReleasedBy
				}
			}
		}
		if got[loss] == "blocked/limit/"+lift && got[lift] == "restored/next/" && got[pause] == "blocked/blocked/"+restore && got[group] == "blocked/stillblocked/"+release && got[restore] == "restored/stillblocked/" && got[release] == "restored/limit/" {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal(got)
		}
		time.Sleep(100 * time.Millisecond)
	}
}

func TestRiskConfirmedNet(t *testing.T) {
	d := newTraderDesk(accounts{})
	if d.lossReason("A", "M", "CNY", 2, "1") != "" {
		t.Fatal("fresh desk")
	}
	d.books[[2]string{"M", "CNY"}] = &traderBook{}
	if d.lossReason("A", "M", "CNY", 2, "1") == "" {
		t.Fatal("missing published snapshot")
	}
	p := fundPicture{currency: "CNY", master: "M", digits: 2, bases: bookBases{"A": {}}, usage: map[string]bookUsage{"A": {held: 500000, margin: 300000, realized: 150, marked: -200, fee: 50}}}
	d.published.Store(&deskPicture{funds: []fundPicture{p}})
	if d.lossReason("A", "M", "CNY", 2, "1.01") != "" || d.lossReason("A", "M", "CNY", 2, "1") == "" || d.lossReason("B", "M", "CNY", 2, "1") == "" {
		t.Fatal("wrong loss or precision")
	}
	if _, ok := (fundPicture{usage: map[string]bookUsage{"A": {realized: -1 << 63, fee: 1}}}).confirmedNet("A"); ok {
		t.Fatal("overflow")
	}
}

// A v16 pause and a historical management-only loss limit must retain
// their distinct meanings when installing the new command type twice.
func TestRiskLossUpgrade(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	_, err := db.Exec(ctx, `ALTER TABLE manager_desk_risk_targets DROP CONSTRAINT manager_desk_risk_targets_action_check;
 ALTER TABLE manager_desk_risk_targets DROP COLUMN loss_threshold;
 ALTER TABLE manager_desk_risk_targets ADD CONSTRAINT manager_desk_risk_targets_action_check CHECK(action IN ('deskPause','deskCloseOnly','deskNoBuy','deskNoSell','deskResume'));
 UPDATE manager_installation SET version=16;
 INSERT INTO manager_risk_cases(source,day,scope,target,currency,kind,metric,threshold,version,contract,side,lots,observation,revision,proposer,reason,state,reviewer,reviewed_at)
 VALUES ('simulation','2026-12-25','account','8001001','CNY','limit','loss','480',1,'','',0,'{}','original','p','test','approved','r',now()),
 ('simulation','2026-12-25','account','8001001','CNY','deskPause','','',0,'','',0,'{}','original','p','test','approved','r',now());
 INSERT INTO manager_desk_risk_targets(command,account_id,day,currency,action)
 SELECT id,target,day,currency,kind FROM manager_risk_cases WHERE kind='deskPause';`)
	if err != nil {
		t.Fatal(err)
	}
	for range 2 {
		if err = initialize(ctx, db); err != nil {
			t.Fatal(err)
		}
		var valid bool
		if err = db.QueryRow(ctx, `SELECT count(*)=1 AND bool_and(action='deskPause' AND loss_threshold IS NULL) FROM manager_desk_risk_targets`).Scan(&valid); err != nil || !valid {
			t.Fatal(err, valid)
		}
	}
}

// A malformed member must not hold up independently valid checks. A
// subsequent retry only persists the original first decision for that key.
func TestRiskDeskPartialRecovery(t *testing.T) {
	db := testDB(t)
	ctx := t.Context()
	_, err := db.Exec(ctx, `ALTER TABLE manager_desk_risk_checks DROP COLUMN outcome, DROP COLUMN admission_reason;
 UPDATE manager_installation SET version=17;
 INSERT INTO manager_trader_desks(day,epoch) VALUES('2026-12-25','epoch1');
 INSERT INTO manager_risk_cases(source,day,scope,target,currency,kind,metric,threshold,version,contract,side,lots,observation,revision,proposer,reason,state,reviewer,reviewed_at)
 VALUES ('simulation','2026-12-25','group','test','CNY','deskPause','','',0,'','',0,'{}','original','p','test','approved','r',now());
 INSERT INTO manager_desk_risk_targets(command,account_id,day,currency,action)
 SELECT id,a,day,currency,kind FROM manager_risk_cases CROSS JOIN unnest(ARRAY['8001001','8001002','8001003']) a WHERE kind='deskPause';
 INSERT INTO manager_desk_risk_checks(command,account_id,epoch,trader,request,line,result)
 SELECT command,account_id,'epoch1','T','old',1,'blocked' FROM manager_desk_risk_targets WHERE account_id='8001003'`)
	if err != nil {
		t.Fatal(err)
	}
	for range 2 {
		if err = initialize(ctx, db); err != nil {
			t.Fatal(err)
		}
	}
	var command string
	if err = db.QueryRow(ctx, "SELECT command::text FROM manager_desk_risk_checks WHERE outcome IS NULL AND admission_reason IS NULL").Scan(&command); err != nil {
		t.Fatal(err)
	}
	_, err = db.Exec(ctx, "ALTER TABLE manager_desk_risk_checks ADD CONSTRAINT demo_fault CHECK(account_id<>'8001001')")
	if err != nil {
		t.Fatal(err)
	}
	d := newTraderDesk(accounts{})
	d.epoch = "epoch1"
	notice := func(request string) {
		rows := []familyDecision{}
		for _, id := range []string{"8001001", "8001002"} {
			rows = append(rows, familyDecision{Account: id, RiskChecks: []deskRiskCheck{{command, "blocked"}}, Reason: "模拟暂停"})
		}
		d.recordRisk(bookTicket{key: [2]string{"T", request}}, rows)
	}
	notice("first")
	if err := d.flushRisk(ctx, db); err == nil {
		t.Fatal("missing member failure")
	}
	if _, ok := d.pendingRisk.Load(riskCheckKey{command, "8001001"}); !ok {
		t.Fatal("lost pending check")
	}
	if _, ok := d.pendingRisk.Load(riskCheckKey{command, "8001002"}); ok {
		t.Fatal("healthy account blocked")
	}
	if _, err = db.Exec(ctx, "ALTER TABLE manager_desk_risk_checks DROP CONSTRAINT demo_fault"); err != nil {
		t.Fatal(err)
	}
	notice("second")
	if err = d.flushRisk(ctx, db); err != nil {
		t.Fatal(err)
	}
	var n int
	if err = db.QueryRow(ctx, `SELECT count(*) FROM manager_desk_risk_checks WHERE request='first' AND outcome='rejected' AND admission_reason='模拟暂停'`).Scan(&n); err != nil || n != 2 {
		t.Fatal(n, err)
	}
}
