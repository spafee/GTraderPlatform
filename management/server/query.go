package main

import (
	"bytes"
	"encoding/csv"
	"errors"
	"net/http"
	"slices"
	"strconv"
	"strings"
	"unicode/utf8"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// A single synthetic business cut drives balances, charts and export. The
// offline IF settings never recalculate pre-existing positions or historic P&L.
var tradeDay = "2026-12-25"

const alertCondition = "(equity > 0 AND margin*100 >= equity*65)"
const fromAccounts = ` FROM manager_accounts` + accountWhere
const accountWhere = ` WHERE ` + accountScopeSQL + ` AND ($4::text='' OR strpos(lower(id || ' ' || name),lower($4))>0)
      AND ($5::text='' OR group_name=$5)
      AND ($6::text='' OR status=$6)
      AND (NOT $7::boolean OR ` + alertCondition + `)
      AND ($8::text='' OR id=$8)
      AND ($9::text='' OR level=$9)
      AND ($10::text='' OR account_type=$10)
      AND ($11::text='' OR purpose=$11)`

var sortFields = map[string]string{
	"id": "id", "name": "name", "group": "group_name", "status": "status",
	"equity": "manager_accounts.equity", "margin": "manager_accounts.margin", "available": "(equity-margin-held-frozen_margin-frozen_fee)", "pnl": "manager_accounts.pnl",
	"fee": "manager_accounts.fee", "risk": "(margin/nullif(equity,0))",
}

type filter struct {
	scope              principal
	ID                 string `json:"id"`
	Query              string `json:"q"`
	Group              string `json:"group"`
	Status             string `json:"status"`
	Purpose            string `json:"purpose"`
	Level              string `json:"level"`
	Type               string `json:"type"`
	Alert              bool   `json:"alert"`
	order              string
	size, offset, days int
}

func pageParams(c *gin.Context) (size, offset int, ok bool) {
	p, errP := strconv.Atoi(c.DefaultQuery("page", "1"))
	n, errN := strconv.Atoi(c.DefaultQuery("size", "20"))
	if errP != nil || errN != nil || n < 1 || n > 100 || p < 1 || p > 1000000 {
		fail(c, 400, "分页参数无效")
		return
	}
	return n, (p - 1) * n, true
}

func parseFilter(c *gin.Context) (filter, bool) {
	f := filter{scope: actor(c), ID: c.Query("id"), Query: strings.TrimSpace(c.Query("q")), Group: c.Query("group"), Status: c.Query("status"), Level: c.Query("level"), Purpose: c.Query("purpose"), Type: c.Query("type")}
	var ok bool
	if f.size, f.offset, ok = pageParams(c); !ok {
		return f, false
	}
	days, err := strconv.Atoi(c.DefaultQuery("days", "30"))
	f.days = days
	sort := sortFields[c.DefaultQuery("sort", "equity")]
	dir := c.DefaultQuery("dir", "desc")
	alert := c.Query("alert")
	validID := idPattern.MatchString(f.ID)
	// Older fund pickers sent a purpose as the sole level filter.
	if f.Purpose == "" && (f.Level == "资金账户" || f.Level == "交易账户") {
		f.Purpose, f.Level = f.Level, ""
	}
	if c.Query("portfolio") == "run" {
		_, idErr := strconv.ParseUint(f.ID, 10, 64)
		validID = idErr == nil
		switch c.Query("sort") {
		case "available":
			sort = "manager_accounts.available"
		case "status":
			sort = "term::numeric"
		case "risk":
			sort = "CASE WHEN equity>0 THEN margin/equity END"
		}
		if !nativeReader(c) {
			fail(c, 403, "无权查询已核账交易明细")
			return f, false
		}
		if f.Status != "" || f.Level != "" || f.Purpose != "" || f.Type != "" {
			fail(c, 400, "交易明细不支持按内部账户属性筛选")
			return f, false
		}
	} else if c.Query("portfolio") != "" {
		fail(c, 400, "账户来源无效")
		return f, false
	}
	if (f.ID != "" && !validID) || utf8.RuneCountInString(f.Query) > 80 || strings.ContainsRune(f.Query, 0) ||
		(f.Level != "" && !validAccountLevel(f.Level)) || (f.Purpose != "" && !validAccountPurpose(f.Purpose)) || (f.Type != "" && !validAccountType(f.Type)) || (f.Group != "" && !validGroup(f.Group)) || (f.Status != "" && !validStatus(f.Status)) ||
		err != nil || (f.days != 0 && f.days != 7 && f.days != 30 && f.days != 90) || sort == "" || (dir != "asc" && dir != "desc") ||
		(alert != "" && alert != "true" && alert != "false") {
		fail(c, 400, "查询条件、排序或周期无效")
		return f, false
	}
	f.Alert = alert == "true"
	f.order = " ORDER BY " + sort + " " + dir + " NULLS LAST,id"
	return f, true
}

func (f filter) args() []any {
	return append(f.scope.scopeArgs(), f.Query, f.Group, f.Status, f.Alert, f.ID, f.Level, f.Type, f.Purpose)
}

func (f filter) readSQL() string {
	return "SELECT " + accountFields + fromAccounts + f.order + " LIMIT $12 OFFSET $13"
}

type grouped struct {
	Group  string `json:"group"`
	Equity string `json:"equity"`
	Count  int    `json:"count"`
}
type snapshot struct {
	Date      string `json:"date"`
	Equity    string `json:"equity"`
	Margin    string `json:"margin"`
	Available string `json:"available"`
	PnL       string `json:"pnl"`
}

// The revision covers all authorized rows, not just one table page. Include
// identities so offsetting additions/removals cannot leave a stale revision.
const revisionSQL = `SELECT encode(sha256(convert_to(coalesce(string_agg(id || '/' || version::text, ',' ORDER BY id),''),'UTF8')),'hex')
FROM manager_accounts WHERE ` + accountScopeSQL

func summarize() string {
	return `SELECT (` + revisionSQL + `), count(*), count(*) FILTER(WHERE ` + alertCondition + `),
    coalesce(sum(equity),0.00)::text,coalesce(sum(margin),0.00)::text,
    coalesce(sum(equity-margin-held-frozen_margin-frozen_fee),0.00)::text,coalesce(sum(pnl),0.00)::text,
    coalesce(sum(fee),0.00)::text,round(sum(margin)*100/nullif(sum(equity),0),2)::text,
    coalesce(sum(held),0.00)::text,coalesce(sum(frozen_margin),0.00)::text,coalesce(sum(frozen_fee),0.00)::text,
    to_char(max(book.updated_at) AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"')
    FROM manager_accounts LEFT JOIN (
        SELECT account_id,updated_at FROM manager_fund_balances WHERE currency='CNY' AND day=DATE '` + tradeDay + `'
    ) book ON book.account_id=manager_accounts.id` + accountWhere
}
func historySQL() string {
	return `WITH selected AS (
    SELECT id,equity,margin,pnl,held+frozen_margin+frozen_fee AS frozen` + fromAccounts + `
), series AS (
    SELECT trade_day,h.equity,h.margin,h.pnl,0::numeric AS frozen
    FROM manager_history h JOIN selected s ON s.id=h.account_id
    UNION ALL
    SELECT DATE '` + tradeDay + `',equity,margin,pnl,frozen FROM selected
)
SELECT to_char(trade_day,'YYYY-MM-DD'),sum(equity)::text,sum(margin)::text,sum(equity-margin-frozen)::text,sum(pnl)::text
FROM series GROUP BY trade_day ORDER BY trade_day DESC LIMIT $12`
}
func collectAccounts(rows pgx.Rows) ([]account, error) {
	return pgx.CollectRows(rows, func(row pgx.CollectableRow) (account, error) { return scanAccount(row) })
}

func (a accounts) list(c *gin.Context) {
	f, ok := parseFilter(c)
	if !ok {
		return
	}
	if c.Query("portfolio") == "run" {
		a.nativePortfolio(c, f, false)
		return
	}
	ctx := c.Request.Context()
	var total, alerts int
	var revision string
	var updatedAt *string
	var s summary
	var items []account
	groups := []grouped{}
	trend := []snapshot{}
	// Repeatable read prevents concurrent changes to the account filter from
	// making the table, chart and group totals disagree within one response.
	opts := pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}
	err := pgx.BeginTxFunc(ctx, a.db, opts, func(tx pgx.Tx) error {
		args := f.args()
		err := tx.QueryRow(ctx, summarize(), args...).Scan(&revision, &total, &alerts, &s.Equity, &s.Margin, &s.Available, &s.PnL, &s.Fee, &s.Risk, &s.Held, &s.FrozenMargin, &s.FrozenFee, &updatedAt)
		if err != nil {
			return err
		}
		rows, err := tx.Query(ctx, f.readSQL(), append(args, f.size, f.offset)...)
		if err != nil {
			return err
		}
		if items, err = collectAccounts(rows); err != nil {
			return err
		}
		// List-only views do not need group breakdowns or historical aggregates.
		if f.days == 0 {
			return nil
		}
		rows, err = tx.Query(ctx, "SELECT group_name,sum(equity)::text,count(*)"+fromAccounts+" GROUP BY group_name ORDER BY group_name", args...)
		if err != nil {
			return err
		}
		if groups, err = pgx.CollectRows(rows, pgx.RowToStructByPos[grouped]); err != nil {
			return err
		}
		rows, err = tx.Query(ctx, historySQL(), append(args, f.days)...)
		if err != nil {
			return err
		}
		trend, err = pgx.CollectRows(rows, pgx.RowToStructByPos[snapshot])
		return err
	})
	if err != nil {
		internal(c, err)
		return
	}
	for i := range items {
		items[i].restrict(f.scope)
	}
	slices.Reverse(trend)
	c.JSON(http.StatusOK, gin.H{
		"items": items, "revision": revision, "total": total, "summary": s, "alertCount": alerts,
		"groups": groups, "trend": trend, "tradingDay": tradeDay, "asOf": tradeDay + "T15:00:00+08:00", "updatedAt": updatedAt,
	})
}

func csvName(s string) string {
	if strings.ContainsRune("=+-@＝＋－＠", []rune(s)[0]) {
		return "'" + s
	}
	return s
}

func (a accounts) export(c *gin.Context) {
	f, ok := parseFilter(c)
	if !ok {
		return
	}
	if c.Query("portfolio") == "run" {
		a.nativePortfolio(c, f, true)
		return
	}
	ctx := c.Request.Context()
	revision := c.Query("revision")
	if revision == "" {
		fail(c, 400, "请先查询账户，再按当前版本导出")
		return
	}
	const capRows = 10000
	var items []account
	opts := pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}
	err := pgx.BeginTxFunc(ctx, a.db, opts, func(tx pgx.Tx) error {
		var current string
		if err := tx.QueryRow(ctx, revisionSQL, f.scope.scopeArgs()...).Scan(&current); err != nil {
			return err
		}
		if current != revision {
			return errVersion
		}
		rows, err := tx.Query(ctx, f.readSQL(), append(f.args(), capRows+1, 0)...)
		if err != nil {
			return err
		}
		items, err = collectAccounts(rows)
		return err
	})
	switch {
	case errors.Is(err, errVersion):
		fail(c, 409, "账户数据已变更，请刷新后核对并重新导出")
		return
	case err != nil:
		internal(c, err)
		return
	case len(items) > capRows:
		fail(c, 400, "单次导出不能超过 10000 条，请缩小筛选范围")
		return
	}
	var out bytes.Buffer
	out.WriteString("\uFEFF")
	w := csv.NewWriter(&out)
	w.UseCRLF = true
	w.Write([]string{"交易日", "账户编号", "名称", "分组", "交易权限", "币种", "权益", "当日盈亏", "占用保证金", "可用资金", "手续费", "风险度(%)", "配置版本", "申请占用", "冻结保证金", "冻结手续费"})
	for _, r := range items {
		risk := ""
		if r.Risk != nil {
			risk = *r.Risk
		}
		w.Write([]string{tradeDay, r.ID, csvName(r.Name), csvName(r.Group), r.Status, "CNY", r.Equity, r.PnL, r.Margin, r.Available, r.Fee, risk, strconv.FormatInt(r.Version, 10), r.Held, r.FrozenMargin, r.FrozenFee})
	}
	w.Flush()
	if err = w.Error(); err != nil {
		internal(c, err)
		return
	}
	details := gin.H{"revision": revision, "filter": f, "count": len(items), "tradingDay": tradeDay}
	if err = record(ctx, a.db, c.GetString("username"), "导出明细", "账户资金", "", details); err != nil {
		internal(c, err)
		return
	}
	c.Header("Content-Disposition", "attachment; filename=accounts-"+tradeDay+".csv")
	c.Data(200, "text/csv; charset=utf-8", out.Bytes())
}
