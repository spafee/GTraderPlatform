package main

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"gtrader/manager/internal/traderlogin"
	"net"
	"net/http"
	"net/http/httputil"
	"net/url"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"testing"
	"time"
)

// Exercise the production entry point in a child, also on race-test CI
// where a separate manager binary isn't built.
func TestSplitChild(t *testing.T) {
	if os.Getenv("MANAGER_TEST_CHILD") != "trader-split" {
		t.Skip("subprocess only")
	}
	if err := run(); err != nil {
		t.Fatal(err)
	}
}

type splitHandler struct {
	http.Handler
	port int
}

func splitProcess(t *testing.T, dsn, mode string) (*splitHandler, func()) {
	t.Helper()
	binary, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	args := []string{"-test.run=^TestSplitChild$"}
	if b := os.Getenv("MANAGER_TEST_BINARY"); b != "" {
		binary = b
		args = nil
	}
	l, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	addr := l.Addr().String()
	_, port, _ := net.SplitHostPort(addr)
	l.Close()
	cmd := exec.CommandContext(t.Context(), binary, args...)
	cmd.Env = fixtureProcessEnv(dsn, "MANAGER_TEST_CHILD=trader-split", "MANAGER_SEPARATE_TRADER=1", "MANAGER_MODE="+mode, "MANAGER_LOCAL_PORT="+port)
	if mode == "api" {
		cmd.Env = append(cmd.Env, "MANAGER_ADMIN_PASSWORD="+testPassword("admin"), "MANAGER_VIEWER_PASSWORD="+testPassword("viewer"))
	} else {
		cmd.Env = append(cmd.Env, "MANAGER_MARKET_SOURCE="+os.Getenv("MANAGER_MARKET_SOURCE"))
	}
	return launchSplit(t, cmd, addr, mode)
}

// Run the production binary without inheriting database or account settings.
func splitRouter(t *testing.T, binary string, api, trade *splitHandler) (http.Handler, func()) {
	t.Helper()
	l, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	addr := l.Addr().String()
	l.Close()
	_, port, _ := net.SplitHostPort(addr)
	cmd := exec.CommandContext(t.Context(), binary, "-listen", port, "-api", strconv.Itoa(api.port), "-trader", strconv.Itoa(trade.port))
	cmd.Env = []string{"TZ=UTC"}
	return launchSplit(t, cmd, addr, "desk-router")
}

func launchSplit(t *testing.T, cmd *exec.Cmd, addr, mode string) (*splitHandler, func()) {
	t.Helper()
	cmd.Stderr = os.Stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	stop := func() {
		if cmd.ProcessState == nil {
			_ = cmd.Process.Signal(os.Interrupt)
			if err := cmd.Wait(); err != nil {
				t.Error(err)
			}
		}
	}
	t.Cleanup(func() {
		if cmd.ProcessState == nil {
			_ = cmd.Process.Kill()
			_ = cmd.Wait()
		}
	})
	for limit := time.Now().Add(10 * time.Second); time.Now().Before(limit); {
		conn, e := net.DialTimeout("tcp4", addr, 100*time.Millisecond)
		if e == nil {
			conn.Close()
			target := &url.URL{Scheme: "http", Host: addr}
			return &splitHandler{httputil.NewSingleHostReverseProxy(target), conn.RemoteAddr().(*net.TCPAddr).Port}, stop
		}
		time.Sleep(30 * time.Millisecond)
	}
	t.Fatal("test process unavailable", mode)
	return nil, nil
}

func TestTraderSplitProcess(t *testing.T) {
	f, order := familyFixtureWithPolicy(t, strings.Replace(mandateFixturePolicy, `"deposit"`, `"deposit","strategy","condition"`, 1))
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	// Vary one entitlement at a time on a private in-memory copy.
	tx, err := f.db.Begin(t.Context())
	if err != nil {
		t.Fatal(err)
	}
	func() {
		defer tx.Rollback(t.Context())
		g, err := currentMandate(t.Context(), tx, order.Account, order.Day)
		if err != nil || g == nil {
			t.Fatal("missing test permission")
		}
		probe := order.mandateProbe
		probe.OrderType, probe.Mode = "condition", "strategy"
		for _, omit := range []string{"", "strategy", "limit", "condition"} {
			copyGrant := *g
			copyGrant.Policy.Rights = nil
			for _, right := range g.Policy.Rights {
				if right != omit {
					copyGrant.Policy.Rights = append(copyGrant.Policy.Rights, right)
				}
			}
			msg, err := probe.evaluate(t.Context(), tx, "正常", &copyGrant)
			if err != nil || (msg == "") != (omit == "") {
				t.Fatalf("omitted %s: %s %v", omit, msg, err)
			}
		}
	}()
	dsn := fixtureDSN(t, f.db)
	a, b := &f.admin, &f.reviewer
	var stopAdmin func()
	a.r, stopAdmin = splitProcess(t, dsn, "api")
	defer func() { stopAdmin() }()
	b.r = a.r
	a.call("GET", "me", "", 200)
	a.call("POST", "trader/login", "{}", 404)
	trade, stopTrader := splitProcess(t, dsn, "trader")
	defer stopTrader()
	client := clientFixture{t: t, r: trade}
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
	signal := order
	signal.Mode, signal.Strategy = "strategy", "signal-A"
	signal.Top = &simTop{Sequence: 1, Exchange: order.At, Received: order.At, Bid: 19999, Ask: 20001, BidLots: 3, AskLots: 4}
	checkTop := func(ref string, status int) {
		t.Helper()
		client.call("POST", "trader/simulate?ref="+ref, fundJSON(a, map[string]any{"orders": []familyOrder{signal}}), status)
	}
	send("quiet", signal, "行情未触发策略")
	checkTop("duplicate", 409)
	once := signal
	once.Strategy, once.OrderType = "once-A", "condition"
	once.Top = nil
	send("missing-top", once, "须提供策略盘口")
	top := *signal.Top
	once.Top = &top
	send("condition-armed", once, "行情未触发策略")
	// Before the first order, a quiet observation has already pinned every
	// sibling. Reconcile a reviewed transfer on two idle family members.
	in := fundInput{ClientID: "quiet-transfer", Kind: "allocation", Account: "931001", Peer: "931003", Currency: "CNY", Amount: "100", Reason: "仅观察后划拨"}
	transfer := fundSend(a, fundPreview(a, in, "100.00"))
	client.call("POST", "trader/simulate?ref=held-quiet", fundJSON(a, map[string]any{"orders": []familyOrder{order}}), 409)
	fundReview(b, transfer.ID, "approve", 200)
	signal.Top.Sequence = 3
	checkTop("gap", 409)
	signal.Top.Sequence = 1
	signal.Strategy = "signal-B"
	signal.Top.AskLots++
	checkTop("inconsistent", 409)
	signal.Top.AskLots--
	signal.Strategy = "signal-A"
	signal.Top.Sequence = 2
	signal.Top.Ask = 20000
	send("first", order, `"remaining":"398800.00"`)
	send("signal-denied", signal, "本户可用额度不足")
	top.Sequence, top.Ask = 2, 20000
	send("condition-denied", once, "本户可用额度不足")
	t.Log("verified reviewed allocation after quiet observation before the first order")
	stopAdmin()
	t.Log("management API exited with a five-lot hold")
	send("second", order, "本户可用额度不足")
	step := func(action string, n int, want string) {
		t.Helper()
		got := client.call("POST", "trader/orders", fundJSON(a, orderControl{Action: action, Request: "first", Row: 1, Filled: &n}), 200)
		if !strings.Contains(got.Body.String(), want) {
			t.Fatal(got.Body.String())
		}
	}
	step("query", 0, `"working":5`)
	// Expired credentials confer no trading right during the API outage.
	if _, err := f.db.Exec(t.Context(), "UPDATE manager_trader_sessions SET expires_at=now()-interval '1 second' WHERE digest=$1", sessionDigest(session.Token)); err != nil {
		t.Fatal(err)
	}
	client.call("POST", "trader/simulate?ref=expired", fundJSON(a, map[string]any{"orders": []familyOrder{order}}), 401)
	old := session
	w = client.call("POST", "trader/login", sign(), 200)
	if json.Unmarshal(w.Body.Bytes(), &session) != nil || session.Token == old.Token || session.Book != old.Book {
		t.Fatal("login during outage changed book")
	}
	step("query", 0, `"remaining":"398800.00"`)
	step("cancel", 0, `"state":"pending"`)
	step("fill", 1, `"executed":1`)
	step("fill", 1, `"replay":true`)
	step("confirm", 2, `"remaining":"759520.00"`)
	send("next", order, `"remaining":"158320.00"`)
	a.r, stopAdmin = splitProcess(t, dsn, "api")
	a.call("GET", "me", "", 200)
	query := "mandates/trading-book?day=" + tradeDay + "&account=" + order.Account
	a.call("GET", query, "", 404)
	client.call("GET", query, "", 401)
	client.cookie = a.cookie
	if got := client.call("GET", query, "", 200); !strings.Contains(got.Body.String(), `"remaining":"158320.00"`) {
		t.Fatal(got.Body.String())
	}
	checkExecutions := func() int {
		t.Helper()
		got := client.call("GET", query+"&state=executions&filter=first", "", 200)
		var result struct {
			Total      int
			Executions []executionPicture
		}
		if json.Unmarshal(got.Body.Bytes(), &result) != nil || result.Total != 2 || len(result.Executions) != 2 {
			t.Fatal(got.Body.String())
		}
		newer, older := result.Executions[0], result.Executions[1]
		if newer.Sequence <= older.Sequence || newer.Phase != "confirm" || older.Phase != "pending" || newer.Executed != 2 || older.Executed != 1 {
			t.Fatal(result)
		}
		for _, x := range result.Executions {
			if x.Request != "first" || x.Row != 1 || x.Counter == "" || x.Delta != 1 || x.DeltaFee != "240.00" || x.DeltaMargin != "120000.00" {
				t.Fatal(x)
			}
		}
		return newer.Sequence
	}
	fillSequence := checkExecutions()
	checkSignals := func(count int) {
		t.Helper()
		got := client.call("GET", query+"&state=signals&filter=signal-A", "", 200)
		var result struct {
			Total        int
			Observations []struct {
				Request, Result, Threshold, Bid, Ask, Reason string
				Sequence                                     int
			}
		}
		if json.Unmarshal(got.Body.Bytes(), &result) != nil || result.Total != count || len(result.Observations) != count {
			t.Fatalf("missing signal history %.600s", got.Body.String())
		}
		all := result.Observations
		quiet, denied := all[count-1], all[count-2]
		if quiet.Sequence != 1 || quiet.Request != "quiet" || quiet.Result != "quiet" || quiet.Bid != "19999" || quiet.Ask != "20001" || quiet.Threshold != "20000" ||
			denied.Sequence != 2 || denied.Result != "denied" || denied.Reason != "本户可用额度不足" ||
			count == 3 && (all[0].Sequence != 3 || all[0].Result != "admitted" || all[0].Request != "signal-admitted") {
			t.Fatal(all)
		}
	}
	checkSignals(2)
	step("query", 0, `"position":2`)
	client.call("POST", "trader/orders", `{"action":"cancel","request":"next","row":1}`, 200)
	pendingEvidence := func() string {
		t.Helper()
		got := client.call("GET", query+"&filter=next&state=pending", "", 200)
		var result struct{ Orders []orderPicture }
		if json.Unmarshal(got.Body.Bytes(), &result) != nil || len(result.Orders) != 1 || result.Orders[0].Evidence == nil || result.Orders[0].Evidence.Receipt == "" || len(result.Orders[0].Evidence.Sources) == 0 {
			t.Fatalf("missing admission evidence: %.450s", got.Body.String())
		}
		return fundJSON(a, result.Orders[0].Evidence)
	}
	checkUsage := func(working int64, grant bool) {
		t.Helper()
		got := client.call("GET", query+"&filter=missing", "", 200)
		var v struct {
			Rows []struct {
				Quantities      []contractUsage
				CurrentCaps     *quantityLimits
				QuantityWarning string
			}
		}
		if json.Unmarshal(got.Body.Bytes(), &v) != nil || len(v.Rows) != 1 || len(v.Rows[0].Quantities) != 1 {
			t.Fatalf("missing quantity usage %.480s", got.Body.String())
		}
		r := v.Rows[0]
		q := r.Quantities[0]
		if q.Working != working || q.Day != 2+working || q.Gross != 2+working || (r.CurrentCaps != nil) != grant || (r.QuantityWarning == "") != grant {
			t.Fatal(r)
		}
	}
	checkUsage(5, true)
	originalEvidence := pendingEvidence()
	// Two API replacements must not reset the trading process or its holds.
	checkFamily := func() {
		t.Helper()
		got := client.call("GET", "mandates/trading-book?day="+tradeDay+"&account=931001&view=family&currency=CNY", "", 200)
		var view struct {
			Master, Currency, Remaining, Basis string
			Members                            []struct {
				Account, Remaining, Held, Margin, Fee string
				Pending                               int
			}
		}
		if json.Unmarshal(got.Body.Bytes(), &view) != nil || view.Master != "931001" || view.Currency != "CNY" || view.Basis != "" || view.Remaining != "658320.00" || len(view.Members) != 3 {
			t.Fatalf("family after two one-lot fills and five pending lots: %+v", view)
		}
		master, first, second := view.Members[0], view.Members[1], view.Members[2]
		// The approved 100 transfer is internal. Two fills use 240000
		// margin and 480 fees. Five pending lots still hold 601200.
		if master.Account != "931001" || master.Remaining != "499900.00" || master.Pending != 0 || master.Held != "0.00" ||
			first.Account != order.Account || second.Account != "931003" ||
			first.Held != "601200.00" || first.Margin != "240000.00" || first.Fee != "480.00" || first.Remaining != "158320.00" || first.Pending != 1 ||
			second.Pending != 0 || second.Held != "0.00" || second.Remaining != "100.00" || second.Margin != "0.00" || second.Fee != "0.00" {
			t.Fatalf("changed sibling or pending exposure: %+v", view.Members)
		}
	}
	checkFamily()
	// A new day cannot issue another opening while the old book is live.
	rejectNextDay := func() {
		t.Helper()
		ctx := t.Context()
		tx, err := f.db.Begin(ctx)
		if err != nil {
			t.Fatal(err)
		}
		defer tx.Rollback(ctx)
		if err := verifyTraderBinding(ctx, tx, tradeDay, session.Book); err != nil {
			t.Fatal(err)
		}
		if err := bindTraderDay(ctx, tx, "2026-12-28", "next-day"); err != errDeskConflict {
			t.Fatal("new day claimed pending funds", err)
		}
		var bound bool
		if err := tx.QueryRow(ctx, "SELECT count(*)=1 AND bool_and(day=$1::date AND epoch=$2) FROM manager_trader_desks", tradeDay, session.Book).Scan(&bound); err != nil || !bound {
			t.Fatal("desk identity changed", err)
		}
	}
	rejectNextDay()
	stopAdmin()
	step("query", 0, `"remaining":"158320.00"`)
	checkFamily()
	a.r, stopAdmin = splitProcess(t, dsn, "api")
	b.r = a.r
	a.call("GET", "me", "", 200)
	b.call("GET", "me", "", 200)
	rejectNextDay()
	checkFamily()
	if checkExecutions() != fillSequence || pendingEvidence() != originalEvidence {
		t.Fatal("second API replacement changed fills or admission")
	}
	t.Log("two management replacements preserved the trading book and pending family exposure")
	// A parallel process cannot acquire the book, even with a valid proof.
	other, stopOther := splitProcess(t, dsn, "trader")
	defer stopOther()
	client.r = other
	client.call("POST", "trader/login", sign(), 409)
	client.call("GET", query, "", 409)
	stopTrader()
	client.call("POST", "trader/login", sign(), 409)
	client.call("GET", query, "", 409)
	t.Log("parallel owner did not grant a new opening balance")
	verifyInvalidHandoff(t, &f)
	verifyLostChildHandoff(t, &f, session.Book)

	restored, stopRestored := splitProcess(t, dsn, "trader")
	defer stopRestored()
	trade = restored
	client.r = authorized
	client.call("POST", "trader/orders", `{"action":"query"}`, 401)
	if got := client.call("GET", query+"&filter=next&state=pending", "", 200); !strings.Contains(got.Body.String(), `"total":1`) || !strings.Contains(got.Body.String(), `"state":"pending"`) {
		t.Fatal("missing restored admin order")
	}
	checkUsage(5, true)
	if checkExecutions() != fillSequence {
		t.Fatal("handoff changed fills")
	}
	rejectNextDay()
	checkFamily()
	if pendingEvidence() != originalEvidence {
		t.Fatal("planned handoff changed admission evidence")
	}
	previous := session
	w = client.call("POST", "trader/login", sign(), 200)
	if json.Unmarshal(w.Body.Bytes(), &session) != nil || session.Book != previous.Book || session.Token == previous.Token {
		t.Fatal("wrong resumed identity")
	}
	step("query", 0, `"remaining":"158320.00"`)
	step("query", 0, `"position":2`)
	send("first", order, `"remaining":"398800.00"`)
	send("overdraw", order, "本户可用额度不足")
	for _, op := range []string{"cancel", "confirm"} {
		got := client.call("POST", "trader/orders", fundJSON(a, map[string]any{"action": op, "request": "next", "row": 1, "filled": 0}), 200)
		if op == "cancel" && (!strings.Contains(got.Body.String(), `"replay":true`) || !strings.Contains(got.Body.String(), `"state":"pending"`)) {
			t.Fatal("pending cancellation lost")
		}
		if op == "confirm" && !strings.Contains(got.Body.String(), `"remaining":"759520.00"`) {
			t.Fatal(got.Body.String())
		}
	}
	checkUsage(0, true)
	checkSignals(2)
	t.Log("planned restart recovered original hold, fees, cancellation and position")
	send("signal-denied", signal, "本户可用额度不足")
	checkTop("duplicate-after-recovery", 409)
	send("condition-denied", once, "本户可用额度不足")
	top.Sequence = 3
	blocked := func(ref string) {
		t.Helper()
		client.call("POST", "trader/simulate?ref="+ref, fundJSON(a, map[string]any{"orders": []familyOrder{once}}), 409)
	}
	blocked("condition-rearm")
	once.OrderType = "limit"
	blocked("condition-conversion")
	once.Top = nil
	blocked("condition-direct")
	once.Top = &top
	once.OrderType = "condition"
	signal.Top.Sequence = 3
	send("signal-admitted", signal, `"remaining":"158320.00"`)
	send("manual-denied", order, "本户可用额度不足")
	for _, op := range []string{"cancel", "confirm"} {
		client.call("POST", "trader/orders", fundJSON(a, map[string]any{"action": op, "request": "signal-admitted", "row": 1, "filled": 0}), 200)
	}
	checkUsage(0, true)
	once.Strategy = "once-B"
	top.Sequence, top.Ask = 1, 20001
	send("next-armed", once, "行情未触发策略")
	top.Sequence, top.Ask = 2, 20000
	send("next-admitted", once, `"remaining":"158320.00"`)
	for _, op := range []string{"cancel", "confirm"} {
		client.call("POST", "trader/orders", fundJSON(a, map[string]any{"action": op, "request": "next-admitted", "row": 1, "filled": 0}), 200)
	}
	top.Sequence = 3
	blocked("condition-after-cancel")
	gotCondition := client.call("GET", query+"&state=signals&filter=once-B", "", 200).Body.String()
	if strings.Count(gotCondition, `"conditional":true`) != 2 || !strings.Contains(gotCondition, `"result":"admitted"`) {
		t.Fatal(gotCondition)
	}
	checkUsage(0, true)
	t.Log("one-shot rejection survived recovery and cancelled conditional order remained consumed")
	t.Log("shared strategy and manual holds survived recovery without replaying the prior signal")
	// A status change invalidates the old revision. The login may still
	// reduce today's exposure once the new permission has a core receipt.
	profile := profileFor(a, order.Account).Account
	profile.Status = "只平仓"
	updateProfile(a, profile, 200)
	checkUsage(0, false)
	b.r = a.r
	policy := strings.Replace(`{"grossLots":"1","dayLots":"1",`+mandateFixturePolicy[1:], `"deposit"`, `"deposit","sell","closeToday"`, 1)
	for _, id := range submitMandates(t, *a, `["931002"]`, tradeDay, "", `"policy":`+policy, 200) {
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
	}
	if err := receivePermissions(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	w = client.call("POST", "trader/login", sign(), 200)
	if json.Unmarshal(w.Body.Bytes(), &session) != nil || session.Token == "" {
		t.Fatal("close only login")
	}
	send("no-open", order, "只平仓")
	signal.Top.Sequence = 4
	send("withdrawn-signal", signal, "只平仓")
	checkSignals(3) // Pre-admission refusals are not core observations.
	reduction := order
	reduction.Direction, reduction.Offset, reduction.Lots, reduction.Price = "sell", "closeToday", 2, "4010"
	inventory := func(n, locked int, margin string) {
		t.Helper()
		got := client.call("GET", query, "", 200)
		var result struct {
			Rows []struct {
				Positions  []positionPicture
				Quantities []contractUsage
			}
		}
		if json.Unmarshal(got.Body.Bytes(), &result) != nil || len(result.Rows) != 1 || result.Rows[0].Positions == nil {
			t.Fatalf("missing inventory: %.450s", got.Body.String())
		}
		u := result.Rows[0].Quantities
		if len(u) != 1 || u[0].Gross != int64(n) || u[0].Day != 2 || u[0].DayLeft != "0" || u[0].GrossLeft != strconv.Itoa(max(0, 1-n)) {
			t.Fatal(u)
		}
		rows := result.Rows[0].Positions
		if n == 0 {
			if len(rows) != 0 {
				t.Fatal(rows)
			}
			return
		}
		if len(rows) != 1 || rows[0].Contract != order.Contract || rows[0].Side != "long" || rows[0].Lots != n || rows[0].Locked != locked || rows[0].Free != n-locked || rows[0].Margin != margin || rows[0].Average != "4000" {
			t.Fatal(rows)
		}
	}
	inventory(2, 0, "240000.00")
	send("reduce", reduction, `"before":{"gross":2,"day":2}`)
	inventory(2, 2, "240000.00")
	send("blocked", reduction, "可平今仓不足")
	report := func(op string, n int, want string) {
		t.Helper()
		got := client.call("POST", "trader/orders", fundJSON(a, orderControl{Action: op, Request: "reduce", Row: 1, Filled: &n}), 200)
		if !strings.Contains(got.Body.String(), want) {
			t.Fatal(got.Body.String())
		}
	}
	report("cancel", 0, `"state":"pending"`)
	inventory(2, 2, "240000.00")
	report("fill", 1, `"released":"120000.00"`)
	report("fill", 1, `"replay":true`)
	inventory(1, 1, "120000.00")
	report("confirm", 1, `"remaining":"882279.40"`)
	inventory(1, 0, "120000.00")
	reduction.Lots, reduction.Filled, reduction.Price = 1, 1, "3990"
	send("last", reduction, `"realized":"-3000.00"`)
	inventory(0, 0, "")
	got := client.call("GET", query, "", 200).Body.String()
	for _, match := range []string{`"realized":"0.00"`, `"margin":"0.00"`, `"fee":"960.00"`, `"remaining":"999040.00"`, `"family":"1499040.00"`} {
		if !strings.Contains(got, match) {
			t.Fatal(match, got)
		}
	}
	var perf struct {
		Pin         string
		Performance []struct {
			Account, Trader, Contract, Product, Counter, Fee, Realized, Net string
			Executed, Lines                                                 int
		}
	}
	family := client.call("GET", "mandates/trading-book?day="+tradeDay+"&account=931001&view=family&currency=CNY", "", 200)
	if json.Unmarshal(family.Body.Bytes(), &perf) != nil || len(perf.Performance) != 1 {
		t.Fatalf("performance: %+v", perf)
	}
	line := perf.Performance[0]
	if line.Account != order.Account || line.Trader == "" || line.Contract != "IF2701" || line.Product != "IF" || line.Counter != "CN01" || line.Executed != 4 || line.Lines != 3 || line.Fee != "960.00" || line.Realized != "0.00" || line.Net != "-960.00" {
		t.Fatalf("replayed or missing executions: %+v", line)
	}
	const exportPath = "mandates/trading-book/export"
	body := func(pin string) string {
		return fundJSON(a, map[string]any{"day": tradeDay, "master": "931001", "currency": "CNY", "pin": pin, "axis": "counter"})
	}
	client.call("POST", exportPath, body("stale"), 409)
	client.call("POST", exportPath, strings.Replace(body(perf.Pin), "{", `{"rows":[],`, 1), 400)
	job := decodePortfolio[reportJob](t, client.call("POST", exportPath, body(perf.Pin), 200))
	if job.State != "queued" || job.ID == "" {
		t.Fatal(job)
	}
	stopRestored()
	if err := runReportJob(t.Context(), f.db); err != nil {
		t.Fatal(err)
	}
	if jobs := jobsFor(a); len(jobs) != 1 || jobs[0].Rows != 2 || jobs[0].State != "ready" {
		t.Fatal(jobs)
	}
	file := a.call("GET", "reports/jobs/"+job.ID+"/download", "", 200)
	verifyDeskWorkbook(t, file.Body.Bytes(), perf.Pin)
	// Consume the same handoff concurrently. At most one candidate receives its original epoch.
	results := make(chan *traderDesk, 2)
	for range 2 {
		go func() {
			d := newTraderDesk(accounts{f.db})
			if err := d.resume(t.Context()); err != nil {
				t.Error(err)
			}
			results <- d
		}()
	}
	owners := 0
	for range 2 {
		d := <-results
		if d.epoch == session.Book {
			owners++
			if len(d.orders) != 6 || d.orders[1].decision.Cancelled != 5 ||
				d.orders[2].request != "signal-admitted" || d.orders[2].decision.Cancelled != 5 || len(d.orders[2].book.signals) != 7 ||
				d.orders[3].request != "next-admitted" || d.orders[3].decision.Cancelled != 5 || d.orders[4].decision.realized != 300000 || d.orders[5].decision.Position != 0 {
				t.Error("lost post-restart confirmation")
			}
			for _, book := range d.books {
				book.freeze()
			}
			if d.seal(t.Context()) == nil {
				t.Error("published frozen owner")
			}
		}
	}
	if owners != 1 {
		t.Fatalf("resumed %d owners", owners)
	}
	var count int
	if err := f.db.QueryRow(t.Context(), "SELECT count(*) FROM manager_trader_handoff").Scan(&count); err != nil || count != 0 {
		t.Fatal("image reused")
	}

}

func approveSplitTrader(t *testing.T, a, b *clientFixture, preferred string) func() string {
	t.Helper()
	const addr = "02:00:00:00:00:01"
	pub, key, _ := ed25519.GenerateKey(rand.Reader)
	const path = "mandates/devices"
	w := a.call("POST", path, fundJSON(a, map[string]any{"trader": "T01", "window": traderWindow{Preferred: preferred}, "restricted": true, "version": 0, "addresses": []string{addr}, "keys": []string{base64.StdEncoding.EncodeToString(pub)}, "reason": "独立进程联验"}), 200)
	var v deviceView
	if json.Unmarshal(w.Body.Bytes(), &v) != nil || v.Pending == nil {
		t.Fatal("pending policy")
	}
	b.call("POST", path, fundJSON(a, map[string]any{"trader": "T01", "version": v.Pending.Version, "decision": "approved", "reason": "独立进程复核"}), 200)
	return func() string { return fundJSON(a, traderlogin.Sign("T01", addr, key)) }
}
