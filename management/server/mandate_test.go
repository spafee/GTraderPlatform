package main

import (
	"encoding/json"
	"strings"
	"testing"
)

const mandateFixturePolicy = `{"markets":["CFFEX"],"products":["IF"],"contracts":["IF2701"],"rights":["buy","open","limit","speculation","day","deposit"]}`
const mandateTestAt = `{"account":"8001001","day":"2026-12-25","action":"order","at":"2026-12-25T02:00:00Z","direction":"buy","offset":"open","orderType":"limit","purpose":"speculation","mode":"manual","contract":"IF2701","overnight":false}`
const mandateApprove = `{"approve":true,"reason":"双人复核"}`

func mandateFixture(t *testing.T) (clientFixture, clientFixture) {
	t.Helper()
	admin, operator := accessFixture(t)
	admin.call("PUT", "access/roles", `{"name":"核对岗","permissions":["accounts.read","mandates.read","mandates.write","review"],"version":1,"reason":"申请和复核权限"}`, 200)
	signInOperator(&operator, accessPassword)
	return admin, operator
}
func submitMandates(t *testing.T, user clientFixture, ids, from, until, source string, status int) []string {
	t.Helper()
	w := user.call("POST", "mandates", `{"accounts":`+ids+`,"from":"`+from+`","until":"`+until+`","reason":"离线批量授权",`+source+`}`, status)
	if status != 200 {
		return nil
	}
	var out struct {
		IDs []string `json:"ids"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &out); err != nil || len(out.IDs) == 0 {
		t.Fatal(w.Body.String())
	}
	return out.IDs
}
func TestMandateTemplateAndReview(t *testing.T) {
	admin, operator := mandateFixture(t)
	viewer := clientFixture{t: t, r: admin.r}
	viewer.signIn("viewer")
	const template = `{"name":"日盘","version":0,"policy":` + mandateFixturePolicy + `,"reason":"新建模板"}`
	operator.call("POST", "mandates/templates", template, 403)
	admin.call("POST", "mandates/templates", template, 200)
	admin.call("POST", "mandates/templates", template, 409)
	viewer.call("POST", "mandates", "{}", 403)
	const source = `"template":"日盘","templateVersion":1`
	submitMandates(t, operator, `["8001001","8001003"]`, tradeDay, "", source, 404)
	if w := admin.call("GET", "mandates", "", 200); strings.Contains(w.Body.String(), "8001001") {
		t.Fatal("partial batch")
	}
	batch := submitMandates(t, operator, `["8001001","8001002"]`, tradeDay, "", source, 200)
	submitMandates(t, operator, `["8001001"]`, tradeDay, "", source, 409)
	admin.call("POST", "mandates/templates", strings.NewReplacer(`"version":0`, `"version":1`, "buy", "sell").Replace(template), 200)
	submitMandates(t, operator, `["8001005"]`, tradeDay, "", source, 409)
	operator.call("POST", "mandates/"+batch[0]+"/review", mandateApprove, 403)
	review := "mandates/" + batch[0] + "/review"
	check := func(body string, allowed bool, phrase string) {
		t.Helper()
		w := viewer.call("POST", "mandates/check", body, 200)
		var r struct {
			Allowed bool
			Reason  string
		}
		if err := json.Unmarshal(w.Body.Bytes(), &r); err != nil || r.Allowed != allowed || !strings.Contains(r.Reason, phrase) {
			t.Fatalf("%s -> %s", body, w.Body.String())
		}
	}
	check(mandateTestAt, false, "无有效授权")
	admin.call("POST", review, mandateApprove, 200)
	admin.call("POST", review, mandateApprove, 409)
	admin.call("POST", "mandates/"+batch[1]+"/review", `{"approve":false,"reason":"不予批准"}`, 200)
	check(mandateTestAt, true, "")
	for _, tc := range [][3]string{{"buy", "sell", "买卖"}, {"02:00", "03:30", "交易时段"}, {"manual", "strategy", "策略"}, {"false", "true", "隔夜"}, {"open", "close", "开平"}, {"speculation", "hedge", "用途"}, {"limit", "market", "类型"}, {"limit", "condition", "类型"}, {"8001001", "8001002", "无有效授权"}} {
		check(strings.Replace(mandateTestAt, tc[0], tc[1], 1), false, tc[2])
	}
	check(`{"account":"8001001","day":"2026-12-25","action":"deposit"}`, true, "")
	check(`{"account":"8001001","day":"2026-12-25","action":"withdraw"}`, false, "未授予")
	viewer.call("POST", "mandates/check", strings.Replace(mandateTestAt, "buy", "open", 1), 400)
	operator.call("GET", "mandates?account=8001003", "", 404)
	w := operator.call("GET", "mandates?account=8001001&day=2026-12-25&state=pending", "", 200)
	if !strings.Contains(w.Body.String(), `"templateVersion":1`) || !strings.Contains(w.Body.String(), `"items":[]`) {
		t.Fatal(w.Body.String())
	}
	ids := submitMandates(t, admin, `["8001001"]`, "2026-12-26", "2026-12-27", `"policy":`+mandateFixturePolicy, 200)
	operator.call("POST", "mandates/"+ids[0]+"/review", mandateApprove, 200)
	check(`{"account":"8001001","day":"2026-12-28","action":"deposit"}`, false, "无有效授权")
	check(mandateTestAt, true, "")
}

func TestMandateScopesAndStaleAccount(t *testing.T) {
	admin, operator := mandateFixture(t)
	const source = `"policy":` + mandateFixturePolicy
	for _, bad := range []string{strings.Replace(source, "CFFEX", "SHFE", 1), strings.Replace(source, `"buy"`, `"buy","buy"`, 1), strings.Replace(source, `"IF2701"`, `"UNKNOWN"`, 1)} {
		submitMandates(t, admin, `["8001001"]`, tradeDay, "", bad, 400)
	}
	ids := submitMandates(t, admin, `["8001003","8001005"]`, tradeDay, "", source, 200)
	operator.call("POST", "mandates/"+ids[0]+"/review", mandateApprove, 404)
	if w := operator.call("GET", "mandates", "", 200); strings.Contains(w.Body.String(), "8001003") {
		t.Fatal("leaked scope")
	}
	admin.call("PUT", "accounts/8001005", `{"id":"8001005","name":"自营二号","group":"自营交易","status":"已冻结","version":1,"marginRate":"14","openRate":"0.003","closeRate":"0.003","todayRate":"0.03","reason":"模拟冻结"}`, 200)
	operator.call("POST", "mandates/"+ids[1]+"/review", mandateApprove, 409)
	operator.call("POST", "mandates/"+ids[1]+"/review", `{"approve":false,"reason":"账户有变动"}`, 200)
	for _, status := range []string{"只读", "已冻结", "已停用", "已销户", "其他"} {
		if mandateStatus(status, "deposit", "") == "" || mandateStatus(status, "order", "close") == "" {
			t.Fatal(status)
		}
	}
	if mandateStatus("只平仓", "order", "open") == "" || mandateStatus("只平仓", "order", "close") != "" || mandateStatus("禁止交易", "order", "close") == "" {
		t.Fatal("account restriction")
	}
}

func TestMandateRevocationReceipt(t *testing.T) {
	f := fundSetup(t)
	db := f.db
	ctx := t.Context()
	a := &f.admin
	b := &f.reviewer
	a.call("PUT", "access/roles", `{"name":"资金复核","permissions":["accounts.read","funds.read","mandates.read","review"],"version":1,"reason":"独立核账复核"}`, 200)
	b.signInWith("operator01", accessPassword+"-changed")
	grant := func(day string) string {
		id := submitMandates(t, *a, `["8001001"]`, day, "", `"policy":`+mandateFixturePolicy, 200)[0]
		b.call("POST", "mandates/"+id+"/review", mandateApprove, 200)
		return id
	}
	current := func(day string) *mandateEntry {
		w := a.call("GET", "mandates?account=8001001&day="+day, "", 200)
		var r struct{ Current *mandateEntry }
		if err := json.Unmarshal(w.Body.Bytes(), &r); err != nil {
			t.Fatal(err)
		}
		return r.Current
	}
	id := grant(tradeDay)
	grant("2026-12-29")
	if current(tradeDay).Receipt != "" || current(tradeDay).Command == "" {
		t.Fatal("approval is not delivery")
	}
	for range 2 {
		if err := receivePermissions(ctx, db); err != nil {
			t.Fatal(err)
		}
	}
	if current(tradeDay).Receipt == "" {
		t.Fatal("no independent local receipt")
	}
	const target = "2026-12-28"
	submitMandates(t, *a, `["8001002"]`, target, "", `"revokes":"`+id+`"`, 409)
	rid := submitMandates(t, *a, `["8001001"]`, target, "", `"revokes":"`+id+`"`, 200)[0]
	a.call("POST", "mandates/"+rid+"/review", mandateApprove, 403)
	if current(target) == nil {
		t.Fatal("revocation not approved")
	}
	b.call("POST", "mandates/"+rid+"/review", mandateApprove, 200)
	if current(tradeDay) == nil || current(target) != nil || current("2026-12-29") != nil {
		t.Fatal("superseded grant recovered")
	}
	if err := receivePermissions(ctx, db); err != nil {
		t.Fatal(err)
	}
	var count int
	if err := db.QueryRow(ctx, "SELECT count(*) FROM manager_offline_permissions").Scan(&count); err != nil || count != 3 {
		t.Fatal(count, err)
	}
	if _, err := db.Exec(ctx, "DELETE FROM manager_offline_permissions"); err == nil {
		t.Fatal("mutable receipt")
	}
	grant("2026-12-30")
	if current("2026-12-30") == nil {
		t.Fatal("new approval missing")
	}
}

func TestMandateManualAndCloseToday(t *testing.T) {
	admin, operator := mandateFixture(t)
	p := strings.NewReplacer(`"rights":[`, `"manual":false,"rights":["strategy","closeToday",`).Replace(mandateFixturePolicy)
	ids := submitMandates(t, admin, `["8001001"]`, tradeDay, "", `"policy":`+p, 200)
	operator.call("POST", "mandates/"+ids[0]+"/review", mandateApprove, 200)
	check := func(mode, offset string, allowed bool) {
		t.Helper()
		body := strings.NewReplacer("manual", mode, "open", offset).Replace(mandateTestAt)
		w := admin.call("POST", "mandates/check", body, 200)
		var got struct {
			Allowed bool
			Reason  string
		}
		if json.Unmarshal(w.Body.Bytes(), &got) != nil || got.Allowed != allowed || !allowed && got.Reason == "" {
			t.Fatalf("%s %s: %s", mode, offset, w.Body.String())
		}
	}
	check("manual", "open", false)
	check("strategy", "open", true)
	check("strategy", "closeToday", true)
	check("strategy", "close", false)
	check("algorithm", "closeToday", false)
	if mandateStatus("只平仓", "order", "closeToday") != "" || mandateStatus("只平仓", "order", "open") == "" {
		t.Fatal("close-only status")
	}
}
