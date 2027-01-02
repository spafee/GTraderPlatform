package main

import (
	"encoding/json"
	"slices"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
)

// Each projection applies the current business permissions before filtering,
// counting or paging. Review is always performed by the domain handler itself.
type approvalSource struct {
	kind, path string
	needs      []string
	global     bool
	sql        string
}

var scheduleGrants = []string{"accounts.read", "funds.read", "trades.read", "settlement.read", "rates.read"}

var approvalSources = []approvalSource{
	{"mandate", "/mandates", []string{"accounts.read", "mandates.read"}, false, `
 SELECT id,account,applicant,reason,submitted_at,state,reviewer,review_note,reviewed_at,
 jsonb_build_object('account',account),true
 FROM manager_mandates WHERE account IN (SELECT id FROM visible)`},
	{"rate", "/rates", []string{"accounts.read", "rates.read"}, false, `
 SELECT b.id,(SELECT string_agg(DISTINCT coalesce(nullif(target,''),'系统'),'、') FROM manager_rate_rules WHERE batch_id=b.id),
 b.proposer,b.reason,b.proposed_at,b.state,b.reviewer,b.decision_reason,b.reviewed_at,'{}'::jsonb,($1::boolean OR NOT EXISTS(SELECT FROM manager_rate_rules z WHERE z.batch_id=b.id AND z.scope NOT IN ('group','account')))` + rateVisible},
	{"fund", "/funds", []string{"accounts.read", "funds.read"}, false, `
 SELECT f.id,concat_ws(' → ',account_id,nullif(peer_id,''))||' · '||currency||
 CASE WHEN state='pending' AND plan ? 'firstReviewer' THEN ' · 待终审'
 WHEN state='pending' AND plan->>'twoStage'='true' THEN ' · 待初审' ELSE '' END,applicant,reason,submitted_at,state,reviewer,review_note,reviewed_at,
 jsonb_build_object('account',account_id),CASE WHEN plan ? 'firstReviewer' THEN $12::boolean AND plan->>'firstReviewer'<>$4 ELSE true END FROM manager_fund_requests f
 WHERE account_id IN(SELECT id FROM visible) AND (peer_id='' OR peer_id IN(SELECT id FROM visible))`},
	{"reconcile", "/reconcile", []string{"accounts.read", "funds.read"}, false, `
 SELECT x.id,x.account_id||' · '||x.day::text,e.actor,e.reason,e.at,coalesce(d.state,'pending'),
 coalesce(d.actor,''),coalesce(d.reason,''),d.at,jsonb_build_object('account',x.account_id),x.creator<>$4
 FROM manager_reconcile x JOIN manager_reconcile_events e ON e.reconcile_id=x.id AND e.state='pending'
 LEFT JOIN manager_reconcile_events d ON d.reconcile_id=x.id AND d.version=e.version+1
 WHERE x.account_id IN (SELECT id FROM visible)`},
	{"risk", "/risk-control", []string{"accounts.read", "funds.read", "trades.read", "risk.read"}, false, `
 SELECT r.id,r.target||' · '||r.day::text,r.proposer,r.reason,r.proposed_at,r.state,r.reviewer,r.decision_reason,r.reviewed_at,
 jsonb_build_object('source',r.source,'scope',r.scope,'target',r.target,'day',r.day,'currency',r.currency)||
 CASE WHEN r.scope='account' THEN jsonb_build_object('account',r.target) ELSE '{}'::jsonb END,
 (r.kind<>'liquidate' OR $11::boolean)
 FROM manager_risk_cases r WHERE
 (r.scope='account' AND r.target IN (SELECT id FROM visible)
 OR r.scope='group' AND ($1 OR r.target=ANY($2))
 OR r.scope='family' AND EXISTS(SELECT FROM visible a WHERE a.id=r.target AND a.level='主账户' AND ($1 OR a.group_name=ANY($2))))
 AND NOT EXISTS(SELECT FROM jsonb_array_elements(r.observation->'members') m WHERE NOT EXISTS(SELECT FROM visible a WHERE a.id=m->>'id'))`},
	{"trial", "/trial", []string{"accounts.read", "funds.read", "trades.read", "settlement.read"}, false, `
 SELECT t.id,coalesce(nullif(t.target,''),'全系统')||' · '||t.day::text,t.applicant,t.reason,t.submitted_at,
 coalesce(v.state,'pending'),coalesce(v.reviewer,''),coalesce(v.review_note,''),v.reviewed_at,
 jsonb_build_object('day',t.day,'scope',t.scope,'target',t.target)||CASE WHEN t.scope='account' THEN jsonb_build_object('account',t.target) ELSE '{}'::jsonb END,true` + trialVisible},
	{"release", "/release", []string{"accounts.read", "funds.read", "trades.read", "settlement.read"}, true, `
 SELECT id,'SIMX · '||day::text,requested_by,reason,requested_at,state,reviewer,review_note,reviewed_at,
 jsonb_build_object('day',day),true FROM manager_release_requests`},
	{"roll", "/rollover", []string{"accounts.read", "funds.read", "trades.read", "settlement.read"}, true, `
 SELECT id,day::text||' → '||next_day::text,proposer,reason,proposed_at,state,reviewer,decision_reason,reviewed_at,
 jsonb_build_object('market','SIMX'),true FROM manager_roll_plans`},
	{"schedule", "/rollover", scheduleGrants, true, `
 SELECT id,market||' · '||day::text,proposer,reason,created_at,state,reviewer,decision_reason,reviewed_at,
 jsonb_build_object('schedule','1','desk',market,'day',day),true FROM manager_market_versions`},
	{"posting", "/rollover", scheduleGrants, true, `
 SELECT id,market||' · '||day::text,data->>'proposer','核对结算凭证后上场',
 (data#>>'{at,settle}')::timestamptz,
 CASE WHEN data->>'reviewer'='' THEN 'pending' WHEN data#>>'{steps,publish}'='done' THEN 'applied'
 WHEN data#>>'{steps,publish}'='frozen' THEN 'frozen' ELSE 'approved' END,
 data->>'reviewer',data->>'detail',(data#>>'{at,approve}')::timestamptz,
 jsonb_build_object('schedule','1','desk',market,'day',day),coalesce(data->>'settler','')<>$4
 FROM manager_market_runs WHERE NOT superseded AND data#>>'{steps,settle}'='done'
 AND data->>'evidence'<>'' AND (data->>'reviewer'<>'' OR data#>>'{steps,publish}'='waiting')`},
	{"revision", "/rollover", scheduleGrants, true, `
 SELECT j.id,j.market||' · '||(j.data->>'day'),j.data->>'proposer',j.data->>'reason',
 (j.data->>'created')::timestamptz,j.state,j.data->>'reviewer',j.data->>'detail',
 nullif(j.data->>'reviewedAt','')::timestamptz,
 jsonb_build_object('schedule','1','revisions','1','desk',j.market,'day',j.data->>'day'),
 (j.data->>'prepared'='false' OR ($4<>p.payload->>'Proposer' AND $4<>p.payload->>'Settler'))
 FROM manager_revision_jobs j JOIN manager_revision_plans p ON p.job=j.id
 WHERE j.state NOT IN ('computing','preview','failed')`},
	{"price", "/reference", []string{"reference.read"}, false, `
 SELECT id,contract||' · '||to_char(day,'YYYY-MM-DD')||' · '||settlement::text,applicant,reason,submitted_at,state,
 reviewer,note,reviewed_at,jsonb_build_object('priceReview',id::text),true FROM manager_price_reviews`},
	{"lotPolicy", "/parameters", []string{"reference.read", "monitor.read"}, true, `
 SELECT id,market||' · '||to_char(day,'YYYY-MM-DD')||' · '||CASE WHEN amount=0 THEN '撤销额外上限' ELSE amount::text||' 手' END,
 applicant,reason,submitted_at,state,reviewer,note,reviewed_at,jsonb_build_object('lotReview',id::text),true FROM manager_market_rules WHERE (coalesce(cardinality($13::text[]),0)=0 OR market=ANY($13)) AND setting='maxLots'`},
	{"riskLine", "/parameters", []string{"reference.read", "monitor.read"}, true, `
 SELECT id,market||' · '||to_char(day,'YYYY-MM-DD')||' · '||CASE WHEN amount=0 THEN '撤销预警线' ELSE amount::text||'%' END,
 applicant,reason,submitted_at,state,reviewer,note,reviewed_at,jsonb_build_object('riskLine',id::text),true FROM manager_market_rules WHERE (coalesce(cardinality($13::text[]),0)=0 OR market=ANY($13)) AND setting='riskAlert'`},
	{"policy", "/policy", []string{"monitor.read"}, true, `
 SELECT id,domain||' · v'||version::text,proposer,reason,proposed_at,CASE WHEN state='approved' THEN effect ELSE state END,
 reviewer,decision_reason,reviewed_at,jsonb_build_object('domain',domain),true FROM manager_policy_versions`},
}

const approvalHead = `WITH visible AS (SELECT id,group_name,level FROM manager_accounts WHERE ` + accountScopeSQL + `),
 raw(kind,path,id,target,applicant,reason,at,state,reviewer,note,reviewed_at,params,permitted) AS (
 SELECT ''::text,''::text,0::bigint,''::text,''::text,''::text,now(),''::text,''::text,''::text,now(),'{}'::jsonb,$11::boolean AND $12::boolean AND $13::text[] IS NULL WHERE false`
const approvalTail = `), work AS (
 SELECT *,state='pending' AND applicant<>$4 AND permitted AND $5::boolean AS todo,
 applicant=$4 AS mine,state<>'pending' AS history
 FROM raw WHERE ($6::text='' OR kind=$6) AND
 ($7::text='' OR strpos(lower(concat_ws(' ',target,applicant,reviewer,reason,id)),lower($7))>0)
 ), filtered AS (SELECT * FROM work WHERE CASE $8::text WHEN 'todo' THEN todo WHEN 'mine' THEN mine ELSE history END),
 content AS (SELECT * FROM filtered ORDER BY coalesce(reviewed_at,at) DESC,kind,id DESC,at DESC LIMIT $9 OFFSET $10)
 SELECT (SELECT count(*) FROM work WHERE todo),(SELECT count(*) FROM work WHERE mine),
 (SELECT count(*) FROM work WHERE history),statement_timestamp(),coalesce(jsonb_agg(
 jsonb_build_object('kind',kind,'path',path,'id',id::text,'target',target,'applicant',applicant,'reason',reason,'at',at,
 'state',CASE state WHEN 'pending' THEN '待复核' WHEN 'rejected' THEN '已拒绝' WHEN 'declined' THEN '已驳回'
 WHEN 'approved' THEN CASE kind WHEN 'release' THEN '已复核，待提交' WHEN 'risk' THEN '已管理复核' WHEN 'trial' THEN '试算已复核' ELSE '已通过' END
 WHEN 'queued' THEN '待执行' WHEN 'running' THEN '执行中' WHEN 'applied' THEN '已上场'
 WHEN 'cancelled' THEN '已取消' WHEN 'stale' THEN '已失效'
 WHEN 'open' THEN '已退回' WHEN 'tracked' THEN '跟踪中' WHEN 'verified' THEN '核账通过' WHEN 'confirmed' THEN '已确认'
 WHEN 'unknown' THEN '未决冻结' WHEN 'conflict' THEN '凭据冲突' WHEN 'scheduled' THEN '等待调度' WHEN 'done' THEN '已切换'
 WHEN 'frozen' THEN '冻结' WHEN 'offline' THEN '已审，未接通' WHEN 'active' THEN '管理端生效' WHEN 'archived' THEN '已归档' ELSE '待查证' END,
 'reviewer',reviewer,'note',note,'reviewedAt',reviewed_at,'query',params||CASE WHEN kind IN ('schedule','posting','revision')
 THEN jsonb_build_object('task',kind,'targetId',id::text) ELSE jsonb_build_object('id',id::text) END)
 ORDER BY coalesce(reviewed_at,at) DESC,kind,id DESC,at DESC),'[]'::jsonb) FROM content`

type approvalRecord struct {
	Kind       string            `json:"kind"`
	ID         string            `json:"id"`
	Target     string            `json:"target"`
	Applicant  string            `json:"applicant"`
	Reason     string            `json:"reason"`
	At         string            `json:"at"`
	State      string            `json:"state"`
	Reviewer   string            `json:"reviewer"`
	Note       string            `json:"note"`
	Path       string            `json:"path"`
	Query      map[string]string `json:"query"`
	ReviewedAt *string           `json:"reviewedAt"`
}

func (a accounts) approvals(c *gin.Context) {
	p := actor(c)
	if !p.Can("accounts.read") && !(p.AllAccounts && p.Can("monitor.read")) {
		fail(c, 403, "缺少业务查询权限")
		return
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	kind, view, q := c.Query("kind"), c.DefaultQuery("view", "todo"), strings.TrimSpace(c.Query("q"))
	if !slices.Contains([]string{"todo", "mine", "history"}, view) || kind != "" && !slices.ContainsFunc(approvalSources, func(s approvalSource) bool { return s.kind == kind }) || q != "" && !validText(q, 60) {
		fail(c, 400, "请核对任务筛选条件")
		return
	}
	var sql strings.Builder
	sql.WriteString(approvalHead)
	for _, src := range approvalSources {
		if src.kind == "price" && !p.Can("review") && !p.Can("reference.write") {
			continue
		}
		if kind != "" && kind != src.kind || src.global && !p.AllAccounts || slices.ContainsFunc(src.needs, func(k string) bool { return !p.Can(k) }) {
			continue
		}
		// Only fixed server constants become SQL. Client filter values are bound.
		sql.WriteString(" UNION ALL SELECT '" + src.kind + "','" + src.path + "',src.* FROM (" + src.sql + ") src")
	}
	sql.WriteString(approvalTail)
	var todo, mine, history int64
	var at any
	var data []byte
	err := a.db.QueryRow(c.Request.Context(), sql.String(), append(p.scopeArgs(), p.Username, p.Can("review"), kind, q, view, size, offset, p.Can("risk.liquidate"), p.Can("funds.final"), p.ParameterMarkets)...).Scan(&todo, &mine, &history, &at, &data)
	if err != nil {
		internal(c, err)
		return
	}
	var items []approvalRecord
	if err = json.Unmarshal(data, &items); err != nil {
		internal(c, err)
		return
	}
	for i := range items {
		items[i].Reason = auditText(items[i].Reason)
		items[i].Note = auditText(items[i].Note)
	}
	c.JSON(200, gin.H{"items": items, "total": map[string]int64{"todo": todo, "mine": mine, "history": history}[view], "todo": todo, "mine": mine, "history": history, "at": at})
}

// approvalFocus narrows a business list. Zero means no filter, never a scope override.
func approvalFocus(c *gin.Context) (int64, bool) {
	ids, present := c.GetQueryArray("id")
	if !present || len(ids) == 1 && ids[0] == "" {
		return 0, true
	}
	if len(ids) != 1 || !validFundID(ids[0]) {
		fail(c, 400, "申请编号无效")
		return 0, false
	}
	id, _ := strconv.ParseInt(ids[0], 10, 64)
	return id, true
}
