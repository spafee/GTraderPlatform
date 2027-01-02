package main

import (
	"context"
	_ "embed"
	"errors"
	"fmt"
	"strconv"
	"strings"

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

func (t opsTable) columns() []string { return append(append([]string{}, t.keys...), t.editable...) }

// Cast before assembling JSON. Monetary and rate values must never round-trip via float.
func opsFieldText(col string) string {
	if col == "lasttrade" {
		return "coalesce(to_char(lasttrade,'YYYY-MM-DD'),'')"
	}
	if isOpsDate(col) {
		return "to_char(" + col + ",'YYYY-MM-DD')"
	}
	return col + "::text"
}

func (t opsTable) projection() string {
	var parts []string
	for _, col := range t.columns() {
		parts = append(parts, "'"+col+"',"+opsFieldText(col))
	}
	return "jsonb_build_object(" + strings.Join(parts, ",") + "),version"
}

func registerOps(r *gin.RouterGroup, db *pgxpool.Pool) {
	r.GET("/price-reviews", require("reference.read"), func(c *gin.Context) { listPriceReviews(c, db) })
	r.POST("/price-reviews/batch", require("reference.read"), require("review"), func(c *gin.Context) { reviewPriceBatch(c, db) })
	r.POST("/price-reviews/:id/review", require("reference.read"), require("review"), func(c *gin.Context) { reviewPrice(c, db) })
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
	from, args, err := t.from(q, c.Request.URL.Query())
	if err != nil {
		fail(c, 400, err.Error())
		return
	}
	if markets := actor(c).ParameterMarkets; c.Param("kind") == "parameter" && len(markets) > 0 {
		args = append(args, markets)
		from += fmt.Sprintf(" AND market=ANY($%d::text[])", len(args))
	}
	var total int
	if err = tx.QueryRow(ctx, "SELECT count(*)"+from, args...).Scan(&total); err != nil {
		fail(c, 500, "查询资料失败")
		return
	}
	projection := t.projection()
	if t.table == "manager_ops_priceinput" {
		projection += `,coalesce((SELECT state FROM manager_price_reviews r WHERE r.contract=manager_ops_priceinput.contract AND r.day=manager_ops_priceinput.day AND r.draft=manager_ops_priceinput.version),'legacy'),
 (SELECT p.settlement::text FROM manager_ops_price p WHERE p.contract=manager_ops_priceinput.contract AND p.day=manager_ops_priceinput.day)`
	}
	query := "SELECT " + projection + from + " ORDER BY " + t.order + fmt.Sprintf(" LIMIT %d OFFSET %d", pageSize, (page-1)*pageSize)
	rows, err := tx.Query(ctx, query, args...)
	if err != nil {
		fail(c, 500, "查询资料失败")
		return
	}
	if t.table == "manager_ops_priceinput" {
		type priceRow struct {
			Fields    map[string]string `json:"fields"`
			Version   int               `json:"version"`
			State     string            `json:"state"`
			Published *string           `json:"published"`
		}
		items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[priceRow])
		if err != nil {
			internal(c, err)
			return
		}
		c.JSON(200, gin.H{"items": items, "total": total, "pageSize": pageSize})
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
	if c.Param("kind") == "parameter" {
		if err = parameterGrant(ctx, tx, actor(c).Username, ch.Fields["market"], "system.write"); err != nil {
			policyFail(c, err)
			return
		}
	}
	updated, err := t.write(ctx, tx, c.GetString("username"), ch)
	if err == nil {
		err = tx.Commit(ctx)
	}
	if err != nil {
		status, msg := opsError(err)
		fail(c, status, msg)
		return
	}
	c.JSON(200, updated)
}

func opsError(err error) (int, string) {
	var pg *pgconn.PgError
	var invalid referenceError
	errors.As(err, &pg)
	switch {
	case errors.As(err, &invalid):
		return 400, invalid.Error()
	case errors.Is(err, errOpsRelation):
		return 409, "品种所属市场、币种或合约所属品种不可修改，请新增记录"
	case errors.Is(err, errOpsStale):
		return 409, "记录已变更，请刷新后重新核对"
	case pg != nil && pg.Code == "23505":
		return 409, "相同业务键或外部映射已存在，请核对后编辑"
	case pg != nil && pg.Code == "23503":
		return 400, "引用的上级资料不存在，请先维护对应资料"
	case pg != nil && pg.Code == "23514" && strings.HasPrefix(pg.TableName, "manager_ops_"):
		return 400, "字段不符合该类资料的约束"
	case pg != nil && (pg.Code == "40P01" || pg.Code == "40001"):
		return 409, "其他操作同时修改资料，请刷新再试"
	default:
		return 500, "保存未获确认，请刷新资料并查阅操作日志"
	}
}

func (t opsTable) target(fields map[string]string) string {
	var identity []string
	for _, key := range t.keys {
		// Keep original three-part audit identities for unclassified FX history.
		if key == "basis" && (fields[key] == "" || fields[key] == "legacy") {
			continue
		}
		identity = append(identity, fields[key])
	}
	return strings.Join(identity, " / ")
}

func (t opsTable) write(ctx context.Context, tx pgx.Tx, actor string, ch opsChange) (opsRecord, error) {
	var args []any
	var params, conditions, sets []string
	cols := t.columns()
	for i, col := range cols {
		val := ch.Fields[col]
		if col == "lasttrade" && val == "" {
			args = append(args, nil)
		} else {
			args = append(args, val)
		}
		param := fmt.Sprintf("$%d", i+1)
		params = append(params, param)
		if i < len(t.keys) {
			conditions = append(conditions, col+"="+param)
		} else {
			sets = append(sets, col+"="+param)
		}
	}
	var old *opsRecord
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
		old = &before
		action = "修改" + t.label
		query = "UPDATE " + t.table + " SET " + strings.Join(sets, ",") + ",version=version+1" + where
	}
	if err := t.checkReferences(ctx, tx, ch.Fields, old); err != nil {
		return result, err
	}
	if err := tx.QueryRow(ctx, query+" RETURNING "+t.projection(), args...).Scan(&result.Fields, &result.Version); err != nil {
		return result, err
	}
	if t.table == "manager_ops_priceinput" {
		if err := submitPrice(ctx, tx, actor, ch.Reason, result); err != nil {
			return result, err
		}
	}
	return result, audit(ctx, tx, actor, action, t.target(ch.Fields), ch.Reason, old, result)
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
  (SELECT value::text FROM manager_ops_parameter p WHERE p.market=e.code AND setting='maxLots' AND p.day<=$1::date ORDER BY day DESC LIMIT 1),
  (SELECT amount::int FROM manager_market_rules WHERE setting='maxLots' AND market=e.code AND state='approved' AND day<=$1::date ORDER BY day DESC,id DESC LIMIT 1),
 (SELECT amount::text FROM manager_market_rules WHERE setting='riskAlert' AND market=e.code AND state='approved' AND day<=$1::date ORDER BY day DESC,id DESC LIMIT 1)
 FROM manager_ops_exchange e LEFT JOIN manager_ops_calendar d ON d.market=e.code AND d.day=$1::date
 WHERE coalesce(cardinality($2::text[]),0)=0 OR e.code=ANY($2) ORDER BY e.code`, day, actor(c).ParameterMarkets)
	if err != nil {
		fail(c, 500, "读取结算前置条件失败")
		return
	}
	type readiness struct {
		Market     string  `json:"market"`
		Name       string  `json:"name"`
		Timezone   string  `json:"timezone"`
		State      string  `json:"state"`
		RiskAlert  *string `json:"riskAlert"`
		MaxLots    *string `json:"maxLots"`
		ActiveLots *int    `json:"activeLots"`
		ActiveRisk *string `json:"activeRisk"`
	}
	items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[readiness])
	if err != nil {
		fail(c, 500, "结算前置条件不可用")
		return
	}
	c.JSON(200, gin.H{"day": day, "items": items, "frozen": true, "parameterMarkets": actor(c).ParameterMarkets})
}
