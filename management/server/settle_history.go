package main

import (
	"bytes"
	"context"
	"encoding/csv"
	"slices"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// Do not leak a historical group snapshot after its members leave a user's
// authorized range. A group grant must still cover every archived member.
const trialVisible = ` FROM manager_settlement_trials t
 LEFT JOIN manager_settlement_reviews v ON v.trial_id=t.id
 WHERE ($1::boolean OR (
    (t.scope='account' OR t.scope='group' AND t.target=ANY($2::text[]))
    AND t.members <@ ARRAY(SELECT id FROM manager_accounts WHERE ` + accountScopeSQL + `)))`

const trialDocument = `jsonb_build_object(
 'day',to_char(t.day,'YYYY-MM-DD'),'scope',t.scope,'target',t.target,'kind',t.kind,
 'baseId',coalesce(t.base_id::text,''),'contract',t.contract,'price',t.price,
 'id',t.id::text,'state',coalesce(v.state,'pending'),'applicant',t.applicant,'reason',t.reason,
 'submittedAt',t.submitted_at,'reviewer',coalesce(v.reviewer,''),'reviewNote',coalesce(v.review_note,''),
 'reviewedAt',coalesce(to_char(v.reviewed_at AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"'),''),
 'summary',t.statement->'summary','frozen',true)`

type trialArchive struct {
	Batch     trialBatch     `json:"batch"`
	Statement trialStatement `json:"statement"`
	digest    string
}

func fetchTrial(ctx context.Context, db interface {
	QueryRow(context.Context, string, ...any) pgx.Row
}, p principal, id string) (trialArchive, error) {
	var a trialArchive
	if !validFundID(id) {
		return a, trialError("请核对试算批次编号")
	}
	err := db.QueryRow(ctx, "SELECT "+trialDocument+",t.statement,t.digest"+trialVisible+" AND t.id=$4::text::bigint", append(p.scopeArgs(), id)...).Scan(&a.Batch, &a.Statement, &a.digest)
	return a, err
}

func (s settlementService) list(c *gin.Context) {
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	day, scope, target, state, kind := c.Query("day"), c.Query("scope"), c.Query("target"), c.Query("state"), c.Query("kind")
	if day != "" && !opsDate(day) || scope != "" && !trialScope(scope) || target != "" && !validText(target, 80) ||
		!slices.Contains([]string{"", "pending", "approved", "rejected"}, state) || !slices.Contains([]string{"", "trial", "correction", "recalc"}, kind) {
		fail(c, 400, "请核对试算查询条件")
		return
	}
	const sql = `WITH filtered AS (
   SELECT t.id ` + trialVisible + `
   AND ($4::text='' OR t.day=NULLIF($4,'')::date)
   AND ($5::text='' OR t.scope=$5) AND ($6::text='' OR t.target=$6)
   AND ($7::text='' OR coalesce(v.state,'pending')=$7) AND ($8::text='' OR t.kind=$8)
 ), subset AS (SELECT id FROM filtered ORDER BY id DESC LIMIT $9 OFFSET $10)
 SELECT (SELECT count(*) FROM filtered),coalesce(jsonb_agg(` + trialDocument + ` ORDER BY t.id DESC),'[]')
 FROM subset JOIN manager_settlement_trials t USING(id) LEFT JOIN manager_settlement_reviews v ON v.trial_id=t.id`
	var total int
	var items []trialBatch
	err := s.db.QueryRow(c.Request.Context(), sql, append(actor(c).scopeArgs(), day, scope, target, state, kind, size, offset)...).Scan(&total, &items)
	if err != nil {
		trialFail(c, err)
		return
	}
	c.JSON(200, gin.H{"page": offset/size + 1, "size": size, "total": total, "items": items})
}

func (s settlementService) detail(c *gin.Context) {
	a, err := fetchTrial(c.Request.Context(), s.db, actor(c), c.Param("id"))
	if err != nil {
		trialFail(c, err)
		return
	}
	c.JSON(200, a)
}

func (s settlementService) export(c *gin.Context) {
	user, ctx := actor(c), c.Request.Context()
	a, err := fetchTrial(ctx, s.db, user, c.Param("id"))
	if err != nil {
		trialFail(c, err)
		return
	}
	raw, err := trialCSV(a)
	if err == nil {
		err = record(ctx, s.db, user.Username, "导出结算试算单", a.Batch.ID, "导出已归档的冻结试算单", a.Batch)
	}
	if err != nil {
		trialFail(c, err)
		return
	}
	c.Header("Content-Disposition", "attachment; filename=settlement-trial-"+a.Batch.ID+".csv")
	c.Data(200, "text/csv; charset=utf-8", raw)
}

func trialCSV(a trialArchive) ([]byte, error) {
	b, t := a.Batch, a.Statement
	var dst bytes.Buffer
	dst.WriteString("\ufeff")
	w := csv.NewWriter(&dst)
	// Fixed-width records allow direct reading by spreadsheet and CSV parsers.
	// Only validated monetary/quantity strings may start with a numeric minus.
	row := func(fields ...string) {
		rec := make([]string, 15)
		for i, x := range fields {
			if s := strings.TrimSpace(x); s != "" && !fundAmount.MatchString(x) {
				x = csvName(s)
			}
			rec[i] = x
		}
		_ = w.Write(rec)
	}
	row("管理端冻结试算单", "仅限 simulation 业务样本，不记账、不解冻、不切日", "空值表示未知或不适用")
	row("批次", "交易日", "范围", "目标", "类型", "基准批次", "更正合约", "试算更正价", "状态", "申请人", "申请说明", "申请时间", "复核人", "复核说明", "复核时间")
	row(b.ID, b.Day, b.Scope, b.Target, b.Kind, b.BaseID, b.Contract, b.Price, b.State, b.Applicant, b.Reason, b.SubmittedAt, b.Reviewer, b.ReviewNote, b.ReviewedAt)
	row("样本截止号", "样本时点", "账户数", "委托笔数", "原始成交笔数", "有效手数", "持仓项数", "未决", "异常", "成交差异", "问题数", "样本损益 CNY", "保证金 CNY", "手续费 CNY")
	s := t.Summary
	row(t.Cutoff, t.AsOf, strconv.Itoa(s.Accounts), strconv.Itoa(s.Orders), strconv.Itoa(s.Fills), s.Quantity, strconv.Itoa(s.Positions), strconv.Itoa(s.Pending), strconv.Itoa(s.Abnormal), strconv.Itoa(s.Differences), strconv.Itoa(s.Issues), s.PnL, s.Margin, s.Fee)
	row("核对步骤", "状态", "说明")
	for _, x := range t.Checks {
		row(x.Name, x.Status, x.Detail)
	}
	row("账户", "委托编号", "成交编号", "交易所", "合约", "方向", "状态", "原始手数", "原始成交价", "有效手数", "有效价", "币种", "手续费", "费率依据")
	for _, x := range t.Fills {
		row(x.Account, x.OrderID, x.FillID, x.Market, x.Contract, x.Side, x.Status, x.RawQuantity, x.RawPrice, x.Quantity, x.Price, x.Currency, x.Fee, x.FeeSource)
	}
	row("账户", "交易所", "合约", "方向", "币种", "持仓手数", "开仓均价", "试算结算价", "价格依据", "乘数", "试算损益", "保证金", "保证金依据")
	for _, x := range t.Positions {
		row(x.Account, x.Market, x.Contract, x.Side, x.Currency, x.Quantity, x.AvgPrice, x.Settlement, x.PriceSource, x.Multiplier, x.PnL, x.Margin, x.MarginSource)
	}
	row("账户", "币种", "账面余额", "整户权益", "可用", "账面保证金", "申请占用", "账面手续费", "账面盈亏", "结算汇率", "汇率依据", "折合权益 CNY", "账面截止", "资金对账")
	for _, x := range t.Books {
		row(x.Account, x.Currency, x.Balance, x.Equity, x.Available, x.Margin, x.Held, x.Fee, x.PnL, x.FXRate, x.FXSource, x.BaseEquity, x.UpdatedAt, x.Reconcile)
	}
	row("账户", "合约", "问题类别", "冻结原因与核对差异")
	for _, x := range t.Issues {
		row(x.Account, x.Contract, x.Code, x.Message)
	}
	w.Flush()
	return dst.Bytes(), w.Error()
}
