package main

import (
	"context"
	_ "embed"
	"errors"
	"fmt"
	"math/big"
	"regexp"
	"strconv"
	"strings"
	"time"
	_ "time/tzdata"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed ops.sql
var opsSchema string

type opsRecord struct {
	Fields  map[string]string `json:"fields"`
	Version int               `json:"version"`
}

type opsChange struct {
	opsRecord
	Reason string `json:"reason"`
}

type opsTable struct {
	table, label   string
	keys, editable []string
	order          string
}

// Identifiers are fixed here. All client-supplied values use bound parameters.
var opsTables = map[string]opsTable{
	"exchange":  {"manager_ops_exchange", "交易所", []string{"code"}, []string{"name", "timezone"}, "code"},
	"product":   {"manager_ops_product", "品种", []string{"code"}, []string{"market", "name", "currency"}, "code"},
	"contract":  {"manager_ops_contract", "合约", []string{"code"}, []string{"product", "expires", "multiplier", "tick"}, "code"},
	"fx":        {"manager_ops_fx", "汇率", []string{"base", "quote", "day"}, []string{"rate"}, "day DESC,base,quote"},
	"calendar":  {"manager_ops_calendar", "交易日历", []string{"market", "day"}, []string{"state", "note"}, "day DESC,market"},
	"parameter": {"manager_ops_parameter", "参数草稿", []string{"market", "setting", "day"}, []string{"value"}, "day DESC,market,setting"},
}

func (t opsTable) columns() []string { return append(append([]string{}, t.keys...), t.editable...) }

// Cast before assembling JSON. Monetary and rate values must never round-trip via float.
func (t opsTable) projection() string {
	var parts []string
	for _, col := range t.columns() {
		expr := col + "::text"
		if col == "day" || col == "expires" {
			expr = "to_char(" + col + ",'YYYY-MM-DD')"
		}
		parts = append(parts, "'"+col+"',"+expr)
	}
	return "jsonb_build_object(" + strings.Join(parts, ",") + "),version"
}

var (
	opsCode        = regexp.MustCompile(`^[A-Z][A-Z0-9._-]{0,23}$`)
	opsCurrency    = regexp.MustCompile(`^[A-Z]{3}$`)
	opsPositiveInt = regexp.MustCompile(`^[1-9][0-9]{0,8}$`)
	opsDecimal     = regexp.MustCompile(`^(0|[1-9][0-9]{0,9})(\.[0-9]{1,8})?$`)
)

func opsDate(value string) bool {
	d, err := time.Parse("2006-01-02", value)
	return err == nil && d.Year() > 0
}

func (t opsTable) validate(ch *opsChange) string {
	f := ch.Fields
	cols := t.columns()
	if len(f) != len(cols) {
		return "请核对字段及其数量"
	}
	ch.Reason = strings.TrimSpace(ch.Reason)
	if !validText(ch.Reason, 200) {
		return "变更原因应为 1 至 200 个字"
	}
	for _, key := range cols {
		raw, ok := f[key]
		v := strings.TrimSpace(raw)
		if !ok || ((key != "note" || v != "") && !validText(v, 80)) {
			return "请填写必填项，每项最多 80 个字"
		}
		f[key] = v
		switch key {
		case "code", "market", "product":
			if !opsCode.MatchString(v) {
				return "代码应以大写字母开头，限 24 个字符，可含数字、点、下划线和短横线"
			}
		case "base", "quote", "currency":
			if !opsCurrency.MatchString(v) {
				return "币种代码应为三个大写字母"
			}
		case "timezone":
			if _, err := time.LoadLocation(v); err != nil || v == "Local" {
				return "请填写有效的 IANA 时区"
			}
		case "day", "expires":
			if !opsDate(v) {
				return "请填写有效的日历日期"
			}
		case "state":
			if v != "open" && v != "closed" {
				return "请选择交易日或休市"
			}
		case "setting":
			if v != "riskAlert" && v != "maxLots" {
				return "不支持该参数"
			}
		case "multiplier", "value", "rate", "tick":
			if key == "multiplier" || (key == "value" && f["setting"] == "maxLots") {
				if !opsPositiveInt.MatchString(v) {
					return "乘数或手数应为不超过 9 位的正整数"
				}
				continue
			}
			if !opsDecimal.MatchString(v) {
				return "请输入正数，整数最多 10 位，小数最多 8 位"
			}
			n, ok := new(big.Rat).SetString(v)
			if !ok || n.Sign() <= 0 {
				return "数值必须大于零"
			}
			if key == "value" && n.Cmp(big.NewRat(100, 1)) > 0 {
				return "风险度预警线不可超过 100%"
			}
		}
	}
	if f["base"] != "" && f["base"] == f["quote"] {
		return "基准币种与报价币种不能相同"
	}
	return ""
}

func registerOps(r *gin.RouterGroup, db *pgxpool.Pool) {
	r.GET("/ops/settlement", require("settlement.read"), func(c *gin.Context) { settlementReadiness(c, db) })
	r.GET("/ops/:kind", require("reference.read"), func(c *gin.Context) { listOps(c, db) })
	write := func(c *gin.Context) { saveOps(c, db) }
	r.POST("/ops/:kind", require("reference.read"), opsWrite, write)
	r.PUT("/ops/:kind", require("reference.read"), opsWrite, write)
}

func listOps(c *gin.Context, db *pgxpool.Pool) {
	const pageSize = 20
	t, ok := opsTables[c.Param("kind")]
	if !ok {
		fail(c, 404, "未找到对应的资料类型")
		return
	}
	q := strings.TrimSpace(c.Query("q"))
	page, err := strconv.Atoi(c.DefaultQuery("page", "1"))
	if err != nil || page < 1 || page > 1000000 || (q != "" && !validText(q, 80)) {
		fail(c, 400, "请检查页码和查询条件")
		return
	}
	ctx := c.Request.Context()
	tx, err := db.BeginTx(ctx, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly})
	if err != nil {
		fail(c, 500, "查询资料失败")
		return
	}
	defer tx.Rollback(ctx)
	search := t.columns()
	// Match the user-facing labels in addition to stable wire codes.
	switch c.Param("kind") {
	case "parameter":
		search = append(search, "CASE setting WHEN 'maxLots' THEN '单笔手数上限' ELSE '风险度预警线' END")
	case "calendar":
		search = append(search, "CASE state WHEN 'open' THEN '交易日' ELSE '休市' END")
	}
	from := " FROM " + t.table + " WHERE $1::text='' OR strpos(lower(concat_ws(' '," + strings.Join(search, ",") + ")),lower($1::text))>0"
	var total int
	if err = tx.QueryRow(ctx, "SELECT count(*)"+from, q).Scan(&total); err != nil {
		fail(c, 500, "查询资料失败")
		return
	}
	query := "SELECT " + t.projection() + from + " ORDER BY " + t.order + " LIMIT $2 OFFSET $3"
	rows, err := tx.Query(ctx, query, q, pageSize, (page-1)*pageSize)
	if err != nil {
		fail(c, 500, "查询资料失败")
		return
	}
	items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[opsRecord])
	if err != nil {
		fail(c, 500, "读取资料失败")
		return
	}
	c.JSON(200, gin.H{"items": items, "total": total, "pageSize": pageSize})
}

var errOpsStale = errors.New("record changed")
var errOpsRelation = errors.New("immutable parent or currency")

func saveOps(c *gin.Context, db *pgxpool.Pool) {
	t, ok := opsTables[c.Param("kind")]
	if !ok {
		fail(c, 404, "未找到对应的资料类型")
		return
	}
	var ch opsChange
	if !readBody(c, &ch) {
		return
	}
	if ch.Version < 0 || (c.Request.Method == "POST") != (ch.Version == 0) {
		fail(c, 400, "请检查提交内容和版本")
		return
	}
	if msg := t.validate(&ch); msg != "" {
		fail(c, 400, msg)
		return
	}
	ctx := c.Request.Context()
	tx, err := db.Begin(ctx)
	if err != nil {
		fail(c, 500, "无法开启事务")
		return
	}
	defer tx.Rollback(ctx)
	updated, err := t.write(ctx, tx, c.GetString("username"), ch)
	if err == nil {
		err = tx.Commit(ctx)
	}
	if err != nil {
		var pg *pgconn.PgError
		errors.As(err, &pg)
		switch {
		case errors.Is(err, errOpsRelation):
			fail(c, 409, "品种所属市场、币种或合约所属品种不可修改，请新增记录")
		case errors.Is(err, errOpsStale):
			fail(c, 409, "记录已变更，请刷新后重新核对")
		case pg != nil && pg.Code == "23505":
			fail(c, 409, "相同业务键的记录已存在，请核对后编辑")
		case pg != nil && pg.Code == "23503":
			fail(c, 400, "对应的交易所或品种代码不存在，请先维护上级资料")
		default:
			fail(c, 500, "保存未获确认，请刷新资料并查阅操作日志")
		}
		return
	}
	c.JSON(200, updated)
}

func (t opsTable) write(ctx context.Context, tx pgx.Tx, actor string, ch opsChange) (opsRecord, error) {
	var args []any
	var params, conditions, sets, identity []string
	cols := t.columns()
	for i, col := range cols {
		val := ch.Fields[col]
		args = append(args, val)
		param := fmt.Sprintf("$%d", i+1)
		params = append(params, param)
		if i < len(t.keys) {
			conditions = append(conditions, col+"="+param)
			identity = append(identity, val)
		} else {
			sets = append(sets, col+"="+param)
		}
	}
	var old any
	var result opsRecord
	action := "新增" + t.label
	query := "INSERT INTO " + t.table + " (" + strings.Join(cols, ",") + ") VALUES (" + strings.Join(params, ",") + ")"
	if ch.Version > 0 {
		where := " WHERE " + strings.Join(conditions, " AND ")
		var before opsRecord
		err := tx.QueryRow(ctx, "SELECT "+t.projection()+" FROM "+t.table+where+" FOR UPDATE", args[:len(t.keys)]...).Scan(&before.Fields, &before.Version)
		if errors.Is(err, pgx.ErrNoRows) || (err == nil && before.Version != ch.Version) {
			return result, errOpsStale
		}
		if err != nil {
			return result, err
		}
		// Reparenting would silently change the interpretation of related contracts.
		for _, field := range []string{"market", "product", "currency"} {
			if before.Fields[field] != ch.Fields[field] {
				return result, errOpsRelation
			}
		}
		old = before
		action = "修改" + t.label
		query = "UPDATE " + t.table + " SET " + strings.Join(sets, ",") + ",version=version+1" + where
	}
	if err := tx.QueryRow(ctx, query+" RETURNING "+t.projection(), args...).Scan(&result.Fields, &result.Version); err != nil {
		return result, err
	}
	return result, audit(ctx, tx, actor, action, strings.Join(identity, " / "), ch.Reason, old, result)
}

// Only local calendar and draft settings are known. No authority to infer a receipt.
func settlementReadiness(c *gin.Context, db *pgxpool.Pool) {
	day := c.Query("day")
	if !opsDate(day) {
		fail(c, 400, "请输入有效结算日期")
		return
	}
	rows, err := db.Query(c.Request.Context(), `
 SELECT e.code,e.name,e.timezone,coalesce(d.state,''),
  (SELECT value::text FROM manager_ops_parameter p WHERE p.market=e.code AND setting='riskAlert' AND p.day<=$1::date ORDER BY day DESC LIMIT 1),
  (SELECT value::text FROM manager_ops_parameter p WHERE p.market=e.code AND setting='maxLots' AND p.day<=$1::date ORDER BY day DESC LIMIT 1)
 FROM manager_ops_exchange e LEFT JOIN manager_ops_calendar d ON d.market=e.code AND d.day=$1::date
 ORDER BY e.code`, day)
	if err != nil {
		fail(c, 500, "读取结算前置条件失败")
		return
	}
	type readiness struct {
		Market    string  `json:"market"`
		Name      string  `json:"name"`
		Timezone  string  `json:"timezone"`
		State     string  `json:"state"`
		RiskAlert *string `json:"riskAlert"`
		MaxLots   *string `json:"maxLots"`
	}
	items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[readiness])
	if err != nil {
		fail(c, 500, "结算前置条件不可用")
		return
	}
	c.JSON(200, gin.H{"day": day, "items": items, "frozen": true})
}
