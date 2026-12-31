package main

import (
	"context"
	"errors"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// A segment, not a calendar day, is the accounting boundary. Only immutable
// checked records may contribute. SQL fragments are constants, never client input.
type businessView struct{ title, note, kind, fields, group string }

const fundsKey = "account, body->>'term', body->>'cut'"
const perSegment = "day, body->>'term', body->>'cut'"
const perInstrument = "day, body->>'term', body->>'cut', body->>'venue', body->>'instrument'"
const coordinates = `day::text AS "交易日", body->>'term' AS "交易段", body->>'cut' AS "截止", `
const accountKey = `account AS "交易账户", body->>'term' AS "交易段", body->>'cut' AS "截止", `
const instrumentKey = `day::text AS "交易日", body->>'term' AS "交易段", body->>'cut' AS "截止", body->>'venue' AS "市场", body->>'instrument' AS "合约", `
const receipts = `body->>'receipt' AS "原始回执"`
const amounts = `body->>'balance' AS "余额",body->>'available' AS "可用", body->>'used_margin' AS "已用保证金", body->>'fee' AS "手续费"`
const rates = `body->>'margin_rate' AS "每手保证金", body->>'fee_rate' AS "每手手续费"`

var businessViews = map[string]businessView{
	"stats":        {"分段资金统计", "金额为最小货币单位，按账户分段统计，不跨账户或跨段加总。", "funds", accountKey + `body->>'opening' AS "期初",` + amounts + `,( (body->>'balance')::numeric-(body->>'opening')::numeric )::text AS "余额变动"`, ""},
	"reports":      {"成交汇总", "按市场、合约和方向统计更正后成交。价格为跳数。", "effective", instrumentKey + `body->>'side' AS "方向",count(*)::text AS "记录数", sum((body->>'lots')::numeric)::text AS "生效手数",round(sum((body->>'lots')::numeric*(body->>'ticks')::numeric)/nullif(sum((body->>'lots')::numeric),0),4)::text AS "加权均价"`, perInstrument + ",body->>'side'"},
	"approvals":    {"回执与复核依据", "独立回执不等于人工审批。审批队列仅显示实际申请。", "capital", coordinates + receipts + `,count(*)::text AS "账户数",count(*) FILTER(WHERE comparison<>'matched')::text AS "待核账户数"`, perSegment + ",body->>'receipt'"},
	"directory":    {"已核账交易编号", "列出交易进程实际出现的账户。组织、实名和终端须由管理方维护。", "funds", `account AS "交易账户",min(day)::text AS "首次交易日",max(day)::text AS "最近交易日",count(*)::text AS "交易段数",count(*) FILTER(WHERE body->>'receipt'='confirmed')::text AS "已确认段数"`, "account"},
	"mandates":     {"实际委托范围", "仅列出发生过的委托，不能据此认定账户已获授权。", "submit", instrumentKey + `account AS "交易账户",body->>'book' AS "账簿",count(*)::text AS "提交次数",sum((body->>'order_lots')::numeric)::text AS "提交手数"`, perInstrument + ",account,body->>'book'"},
	"rates":        {"实际计费依据", "展示交易进程使用的每手金额，不折算为管理端的百分比模板。", "funds", accountKey + `day::text AS "交易日",` + rates + `,body->>'filled' AS "成交手数",body->>'fee' AS "手续费",body->>'used_margin' AS "已用保证金"`, ""},
	"ledger":       {"逐单费用与占用", "费用来自订单成本记录，不代表银行出入金。", "cost", accountKey + `day::text AS "交易日",body->>'order' AS "委托号",body->>'notional' AS "名义金额",body->>'fee' AS "手续费",body->>'used_margin' AS "已用保证金",body->>'frozen_margin' AS "冻结保证金",body->>'frozen_fees' AS "冻结手续费"`, ""},
	"reconcile":    {"逐户资金差额", "差额来自委托、成交及成本的独立比对。缺失项不得当作零。", "capital", accountKey + `day::text AS "交易日",body->>'oms_lots' AS "委托成交量",body->>'effective_lots' AS "有效成交量",body->>'fee' AS "账面手续费",body->>'order_fee' AS "逐单手续费合计",body->>'used_margin' AS "账面保证金",body->>'order_margin' AS "逐单保证金合计",body->>'fee_delta'  AS "手续费差额",body->>'margin_delta' AS "保证金差额",body->>'available_delta' AS "可用差额",comparison AS "核对结果"`, ""},
	"risk":         {"资金占用与在途风险", "占用率仅在余额为正时计算，不替代交易风控阈值。", "funds", accountKey + `body->>'working' AS "在途手数",body->>'available' AS "可用",body->>'frozen_margin' AS "冻结保证金",body->>'frozen_fees' AS "冻结手续费", CASE WHEN (body->>'balance')::numeric>0 THEN round((body->>'used_margin')::numeric*100/(body->>'balance')::numeric,4)::text END AS "保证金占比 %"`, ""},
	"risk-control": {"委托处置结果", "按账户查看保留量、拒绝及撤销结果。历史段不可再次发送。", "order", accountKey + `day::text AS "交易日",sum((body->>'reserved')::numeric)::text AS "保留量",sum((body->>'withdrawn')::numeric)::text AS "撤回量",sum((body->>'rejected')::numeric)::text AS "拒绝量",sum((body->>'cancelled')::numeric)::text AS "撤销量"`, fundsKey + ",day"},
	"platform":     {"交易通道", "按分区、市场和会话核对实际提交，交易标识独立于管理侧命名。", "submit", coordinates + `body->>'partition' AS "分区",body->>'venue' AS "市场",body->>'session' AS "会话",count(*)::text AS "提交数",count(DISTINCT account)::text AS "账户数"`, perSegment + ",body->>'partition',body->>'venue',body->>'session'"},
	"reference":    {"市场与合约", "仅显示实际使用的标识，合约乘数、币种及到期日须独立维护。", "order", instrumentKey + `count(DISTINCT account)::text AS "账户数",count(*)::text AS "委托数"`, perInstrument},
	"calendar":     {"实际交易日", "没有委托的日期不能由此推断为休市。", "order", `body->>'venue' AS "市场",day::text AS "交易日",count(DISTINCT body->>'term')::text AS "交易段数",count(*)::text AS "委托数"`, "body->>'venue',day"},
	"settlement":   {"分段结算依据", "按独立核账截止查看余额及回执。正式日结以结算流程为准。", "funds", coordinates + `account AS "交易账户",body->>'opening' AS "期初",` + amounts + "," + receipts, ""},
	"trial":        {"费用与余额复算", "按本段成交量与每手费率复算期末余额，仅作核对。", "capital", accountKey + `day::text AS "交易日",body->>'balance'  AS "记录余额",((body->>'opening')::numeric-(body->>'filled')::numeric*(body->>'fee_rate')::numeric)::text AS "复算余额",body->>'fee_delta' AS "费用差额",comparison AS "核对结果"`, ""},
	"release":      {"平台回执核验", "原始消费回执只确认对应交易段。未决保留冻结，禁止重复提交。", "funds", coordinates + `body->>'generation' AS "代际",body->>'consumer' AS "消费方",` + receipts + `,count(*)::text AS "账户数"`, perSegment + ",body->>'generation',body->>'consumer',body->>'receipt'"},
	"rollover":     {"跨段与交易日切换", "展示实际交易日及上一段日期，未推算后续开市计划。", "funds", coordinates + `body->>'generation' AS "代际",lag(day) OVER(ORDER BY min(line))::text AS "上段交易日",count(*)::text AS "账户数"`, perSegment + ",body->>'generation'"},
	"parameters":   {"运行参数", "版本与计费参数直接读取自交易段，修改管理草稿不改变历史。", "funds", accountKey + `day::text AS "交易日",body->>'partition'  AS "分区",body->>'revision' AS "修订",body->>'projection' AS "投影版本",` + rates, ""},
	"policy":       {"实际运行版本", "只显示运行记录引用的版本。参数变更以发布记录为准。", "funds", coordinates + `body->>'revision' AS "修订",body->>'projection' AS "投影版本",body->>'generation' AS "代际",` + receipts, perSegment + ",body->>'revision',body->>'projection',body->>'generation',body->>'receipt'"},
}

func (a accounts) business(c *gin.Context) {
	v, ok := businessViews[c.Query("page")]
	if !ok {
		fail(c, 400, "无效的业务页面")
		return
	}
	run, _, ok := runtimeSource()
	if !ok {
		fail(c, 503, "未配置交易运行")
		return
	}
	after, err := strconv.ParseInt(c.DefaultQuery("after", "0"), 10, 64)
	if err != nil || after < 0 {
		fail(c, 400, "无效游标")
		return
	}
	ctx, cancel := context.WithTimeout(c.Request.Context(), 10*time.Second)
	defer cancel()
	tx, err := a.db.BeginTx(ctx, pgx.TxOptions{AccessMode: pgx.ReadOnly, IsoLevel: pgx.RepeatableRead})
	if err != nil {
		internal(c, err)
		return
	}
	defer tx.Rollback(ctx)
	var at time.Time
	var frozen bool
	err = tx.QueryRow(ctx, "SELECT captured_at,(frozen OR confirmed<>segments) FROM manager_v2_checks WHERE run=$1", run).Scan(&at, &frozen)
	if errors.Is(err, pgx.ErrNoRows) {
		fail(c, 409, "交易进程尚未完成独立核账")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	if (c.Query("basis") == "business" || c.GetBool("businessExport")) && (runtimeDay == "" || frozen || !at.Equal(runtimeCut)) {
		fail(c, 409, "交易数据已改变，请重新核对")
		return
	}
	cut := run + "-" + strconv.FormatInt(at.UnixMicro(), 10)
	if (after != 0 || c.Query("cut") != "") && c.Query("cut") != cut {
		fail(c, 409, "核账截止已变化，请刷新首屏")
		return
	}
	key, group := "line", ""
	if v.group != "" {
		key = "min(line)"
		group = " GROUP BY " + v.group
	}
	// Every value is returned as text. Even the largest execution IDs and monetary
	// amounts must survive a browser round trip without IEEE-754 conversion.
	termFilter, outer := " AND ($4='' OR body->>'term'=$4)", ""
	day := c.Query("day")
	if day != "" && !opsDate(day) {
		fail(c, 400, "交易日格式错误")
		return
	}
	dateFilter := " AND ($6='' OR day=NULLIF($6,'')::date)"
	if c.Query("page") == "rollover" {
		termFilter, outer = "", " AND ($4='' OR \"交易段\"=$4)"
		dateFilter = ""
		outer += " AND ($6='' OR \"交易日\"=$6)"
	}
	q := `SELECT * FROM (SELECT ` + key + ` AS cursor,` + v.fields + ` FROM manager_v2_proofs
 WHERE run=$1 AND kind=$2 AND line>0 AND ($3='' OR account=$3)
` + termFilter + dateFilter + group + `) page WHERE cursor>$5` + outer + ` ORDER BY cursor LIMIT 51`
	rows, err := tx.Query(ctx, q, run, v.kind, c.Query("account"), c.Query("term"), after, day)
	if err != nil {
		internal(c, err)
		return
	}
	defer rows.Close()
	columns := []string{}
	for _, f := range rows.FieldDescriptions()[1:] {
		columns = append(columns, f.Name)
	}
	items := [][]*string{}
	var cursor, next int64
	for rows.Next() {
		if len(items) == 50 {
			next = cursor
			break
		}
		values := make([]*string, len(columns))
		dest := []any{&cursor}
		for i := range values {
			dest = append(dest, &values[i])
		}
		if err = rows.Scan(dest...); err != nil {
			internal(c, err)
			return
		}
		items = append(items, values)
	}
	if rows.Err() != nil {
		internal(c, rows.Err())
		return
	}
	if c.GetBool("businessExport") {
		rows.Close()
		_ = tx.Rollback(ctx)
		a.exportBusiness(c, columns, items, cut)
		return
	}
	c.JSON(200, gin.H{"run": run, "cut": cut, "checkedAt": at, "frozen": frozen, "title": v.title, "note": v.note, "columns": columns, "items": items, "next": next})
}

// Set once before starting API, heartbeats or workers. An empty or unresolved
// deployment remains proof-only. A later cut requires restarting these readers.
var runtimeDay string
var runtimeCut time.Time

func bindRunDay(ctx context.Context, db *pgxpool.Pool) error {
	run, _, ok := runtimeSource()
	if !ok {
		return errObservation
	}
	var day time.Time
	err := db.QueryRow(ctx, `SELECT p.day,c.captured_at FROM manager_v2_checks c
 JOIN manager_v2_proofs p USING(run) WHERE c.run=$1 AND NOT c.frozen AND c.confirmed=c.segments
 AND p.kind='funds' AND p.line>0 ORDER BY p.day DESC LIMIT 1`, run).Scan(&day, &runtimeCut)
	if errors.Is(err, pgx.ErrNoRows) {
		return nil
	}
	if err != nil {
		return err
	}
	runtimeDay = day.Format(time.DateOnly)
	tradeDay = runtimeDay
	return nil
}

// Dedicated pool prevents admission locks from starving the work they guard.
// FOR SHARE conflicts with the inspector's UPDATE through the end of the job.
var runGuards *pgxpool.Pool

func guardCut(ctx context.Context) (func(), error) {
	run, _, ok := runtimeSource()
	if !ok || runGuards == nil {
		return nil, errObservation
	}
	tx, err := runGuards.Begin(ctx)
	if err != nil {
		return nil, err
	}
	release := func() { _ = tx.Rollback(context.Background()) }
	var ready bool
	err = tx.QueryRow(ctx, "SELECT NOT frozen AND confirmed=segments AND captured_at=$2 FROM manager_v2_checks WHERE run=$1 FOR SHARE", run, runtimeCut).Scan(&ready)
	if err != nil || !ready {
		release()
		return nil, errObservation
	}
	return release, nil
}
