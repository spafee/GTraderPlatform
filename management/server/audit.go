package main

import (
	"bytes"
	"context"
	"crypto/rand"
	_ "embed"
	"encoding/json"
	"fmt"
	"log"
	"net"
	"net/http"
	"regexp"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed audit_extra.sql
var auditExtraSchema string

type auditKey struct{}
type auditRequest struct{ id, terminal, route string }

// Only record the direct peer and a coarse browser family. Never copy header
// values (including User-Agent), arbitrary URL segments, query strings or bodies.
func auditTerminal(r *http.Request) string {
	family := "其他客户端"
	ua := r.UserAgent()
	switch {
	case strings.Contains(ua, "Edg/"):
		family = "Edge"
	case strings.Contains(ua, "Chrome/"), strings.Contains(ua, "CriOS/"):
		family = "Chrome"
	case strings.Contains(ua, "Firefox/"), strings.Contains(ua, "FxiOS/"):
		family = "Firefox"
	case strings.Contains(ua, "Safari/"):
		family = "Safari"
	}
	host, _, _ := net.SplitHostPort(r.RemoteAddr)
	if ip := net.ParseIP(host); ip != nil {
		return family + " · " + ip.String()
	}
	return family
}

func auditContext(db *pgxpool.Pool) gin.HandlerFunc {
	return func(c *gin.Context) {
		meta := auditRequest{rand.Text(), auditTerminal(c.Request), c.Request.Method + " " + c.FullPath()}
		c.Header("X-Request-ID", meta.id)
		ctx := context.WithValue(c.Request.Context(), auditKey{}, meta)
		c.Request = c.Request.WithContext(ctx)
		// Gin recovers panics outside this middleware. Preserve the failure
		// trail without intercepting recovery or recording the panic value.
		completed := false
		defer func() {
			status := c.Writer.Status()
			if !completed {
				status = http.StatusInternalServerError
			}
			if status < 400 || (c.Request.Method == http.MethodGet && status < 500 && status != 403 && !strings.HasSuffix(c.FullPath(), "/export")) {
				return
			}
			username := c.GetString("username")
			if username == "" {
				username = "未认证"
			}
			action, target := auditFailureTarget(c)
			result := "rejected"
			if status >= 500 {
				result = "failed"
			}
			// A rejected or failed transaction cannot carry its own audit.
			// Bound the independent write and keep the original HTTP result.
			saved, cancel := context.WithTimeout(context.WithoutCancel(ctx), 2*time.Second)
			defer cancel()
			_, err := db.Exec(saved, `INSERT INTO manager_audit
                (username,action,target,reason,request_id,terminal,route,result)
                VALUES($1,$2,$3,$4,$5,$6,$7,$8)`,
				username, action, target, fmt.Sprintf("HTTP %d · %s", status, http.StatusText(status)), meta.id, meta.terminal, meta.route, result)
			if err != nil {
				log.Printf("manager audit %s: %T", meta.id, err)
			}
		}()
		c.Next()
		completed = true
	}
}

func auditFailureTarget(c *gin.Context) (string, string) {
	prefix := "查询"
	switch c.Request.Method {
	case http.MethodPost:
		prefix = "新增"
	case http.MethodPut:
		prefix = "修改"
	}
	switch c.FullPath() {
	case "/api/mfa":
		return "动态口令设置", "管理端"
	case "/api/login":
		return "登录", "管理端"
	case "/api/logout":
		return "退出", "管理端"
	case "/api/accounts/export":
		return "导出明细", "账户资金"
	case "/api/accounts", "/api/accounts/:id":
		if id := c.Param("id"); idPattern.MatchString(id) {
			return prefix + "账户", id
		}
		return prefix + "账户", "账户"
	case "/api/ledger/export":
		return "导出资金流水", "资金流水"
	case "/api/funds/preview":
		return "资金试算", "资金申请"
	case "/api/funds/requests":
		return prefix + "资金申请", "资金管理"
	case "/api/funds/requests/:id/review":
		return "复核资金申请", "资金管理"
	case "/api/reconcile/preview":
		return "预览资金对账", "资金对账"
	case "/api/reconcile":
		return prefix + "资金对账", "资金对账"
	case "/api/reconcile/:id/handle":
		return "处理对账差异", "资金对账"
	case "/api/reconcile/:id/review":
		return "复核资金对账", "资金对账"
	case "/api/account-directory":
		return "查询账户目录", "账户档案"
	case "/api/account-templates":
		return prefix + "开户模板", "开户模板"
	case "/api/account-groups":
		return prefix + "账户组", "账户组"
	case "/api/accounts/batch":
		return "批量开户", "账户"
	case "/api/accounts/:id/copy", "/api/accounts/:id/bindings", "/api/accounts/:id/terminals", "/api/accounts/:id/profile":
		name := map[string]string{"/api/accounts/:id/copy": "复制参数草稿", "/api/accounts/:id/bindings": "调整绑定", "/api/accounts/:id/terminals": "管理模拟终端", "/api/accounts/:id/profile": "查询账户档案"}[c.FullPath()]
		if id := c.Param("id"); idPattern.MatchString(id) {
			return name, id
		}
		return name, "账户"
	case "/api/mandates":
		return prefix + "交易权限申请", "交易权限"
	case "/api/mandates/templates":
		return "管理交易权限模板", "交易权限"
	case "/api/mandates/:id/review":
		return "复核交易权限", "交易权限"
	case "/api/mandates/trading-book/export":
		return "申请成交业绩导出", "交易权限"
	case "/api/mandates/trading-book":
		return "核对模拟资金", "交易权限"
	case "/api/mandates/family":
		return "主子账户核心联验", "交易权限"
	case "/api/mandates/check":
		return "权限试算", "交易权限"
	case "/api/rates":
		return prefix + "费率申请", "费率"
	case "/api/rates/:id/review":
		return "复核费率申请", "费率"
	case "/api/rates/trial":
		return "费率试算", "费率"
	case "/api/ops/:kind/export", "/api/ops/:kind/import/preview", "/api/ops/:kind/import/apply", "/api/ops/:kind/rollback/:id":
		if table, ok := opsTables[c.Param("kind")]; ok {
			operations := map[string]string{
				"/api/ops/:kind/export":         "导出",
				"/api/ops/:kind/import/preview": "导入预览",
				"/api/ops/:kind/import/apply":   "批量导入",
				"/api/ops/:kind/rollback/:id":   "恢复版本",
			}
			return operations[c.FullPath()] + table.label, table.label
		}
	case "/api/ops/:kind":
		if table, ok := opsTables[c.Param("kind")]; ok {
			return prefix + table.label, table.label
		}
	case "/api/access/roles":
		return prefix + "角色", "角色"
	case "/api/access/groups":
		return prefix + "用户组", "用户组"
	case "/api/price-reviews/:id/review", "/api/price-reviews/batch":
		return "复核结算价", "价格数据"
	case "/api/access/department":
		return "调整管理用户部门", "管理用户"
	case "/api/policy/market-lots", "/api/policy/market-risk":
		action := "查询"
		if c.Request.Method == http.MethodPost {
			action = "申请"
		}
		if c.FullPath() == "/api/policy/market-lots" {
			return action + "市场单笔手数上限", "市场参数"
		}
		return action + "市场风险度预警线", "市场参数"
	case "/api/policy/market-lots/:id/review":
		return "复核市场单笔手数上限", "市场参数"
	case "/api/policy/market-risk/:id/review":
		return "复核市场风险度预警线", "市场参数"
	case "/api/access/users":
		return prefix + "管理用户", "管理用户"
	case "/api/password":
		return "修改本人密码", "管理用户"
	case "/api/access/reset-password":
		return "重置平台密码", "管理用户"
	case "/api/access/lock":
		return "修改锁定状态", "管理用户"
	case "/api/access/account-login":
		return "绑定账户平台登录", "管理用户"
	case "/api/access/revoke":
		return "强制下线", "用户会话"
	case "/api/audit":
		return "查询日志", "操作日志"
	}
	return "接口请求", c.FullPath()
}

// Filter keys after marshaling so JSON tags, embedded structs, RawMessage and
// nested arrays follow the same rule. Keep exact numbers and new business fields.
var auditSecretKey = regexp.MustCompile(`password|passwd|passphrase|pwd|token|secret|credential|cookie|authorization|apikey|privatekey|accesskey|sessionid|sessionkey|bearer|otpcode|验证码|密码|口令|令牌|密钥`)
var auditKeySeparators = regexp.MustCompile(`[^a-z0-9\p{Han}]`)
var auditSecretText = regexp.MustCompile(`(?i)(?:password|passwd|passphrase|pwd|token|secret|cookie|authorization|api[_-]?key|session[_-]?id|密码|口令|令牌|密钥)["'\s]*[:=：]|\bbearer\s+|\$2[ayb]\$[0-9]{2}\$`)

func auditText(s string) string {
	if auditSecretText.MatchString(s) {
		return "[敏感内容已隐藏]"
	}
	return s
}

func auditClean(v any) any {
	switch x := v.(type) {
	case map[string]any:
		for k, value := range x {
			normalized := auditKeySeparators.ReplaceAllString(strings.ToLower(k), "")
			if auditSecretKey.MatchString(normalized) {
				delete(x, k)
			} else {
				x[k] = auditClean(value)
			}
		}
	case []any:
		for i, value := range x {
			x[i] = auditClean(value)
		}
	case string:
		return auditText(x)
	}
	return v
}

func auditSnapshot(value any) (json.RawMessage, error) {
	if value == nil {
		return nil, nil
	}
	raw, err := json.Marshal(value)
	if err != nil {
		return nil, err
	}
	decoder := json.NewDecoder(bytes.NewReader(raw))
	decoder.UseNumber()
	var document any
	if err = decoder.Decode(&document); err != nil {
		return nil, err
	}
	if document == nil {
		return nil, nil
	}
	return json.Marshal(auditClean(document))
}

func audit(ctx context.Context, tx pgx.Tx, username, action, target, reason string, before, after any) error {
	old, err := auditSnapshot(before)
	if err != nil {
		return err
	}
	next, err := auditSnapshot(after)
	if err != nil {
		return err
	}
	meta, _ := ctx.Value(auditKey{}).(auditRequest)
	_, err = tx.Exec(ctx, `INSERT INTO manager_audit
        (username,action,target,reason,before_value,after_value,request_id,terminal,route)
        VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)`, username, action, auditText(target), auditText(reason), old, next, meta.id, meta.terminal, meta.route)
	return err
}

func record(ctx context.Context, db *pgxpool.Pool, username, action, target, reason string, after any) error {
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error { return audit(ctx, tx, username, action, target, reason, nil, after) })
}

type auditEntry struct {
	ID        int64           `json:"id"`
	At        time.Time       `json:"at"`
	Username  string          `json:"username"`
	Action    string          `json:"action"`
	Target    string          `json:"target"`
	Reason    string          `json:"reason"`
	Before    json.RawMessage `json:"before"`
	After     json.RawMessage `json:"after"`
	RequestID string          `json:"requestId"`
	Terminal  string          `json:"terminal"`
	Route     string          `json:"route"`
	Result    string          `json:"result"`
}

func auditFilters(c *gin.Context) (pgx.NamedArgs, bool) {
	// Requests predating outcome filtering list committed events only.
	result := c.DefaultQuery("result", "success")
	switch result {
	case "all", "success", "failed", "rejected":
	default:
		return nil, false
	}
	args := pgx.NamedArgs{"result": result}
	for _, key := range []string{"q", "username", "target", "action", "requestId"} {
		value := strings.TrimSpace(c.Query(key))
		limit := 80
		if key == "target" {
			limit = 200
		}
		if value != "" && !validText(value, limit) {
			return nil, false
		}
		args[key] = value
	}
	location := time.FixedZone("Beijing", 8*60*60)
	for _, key := range []string{"from", "to"} {
		args[key] = nil
		if value := c.Query(key); value != "" {
			day, err := time.ParseInLocation(time.DateOnly, value, location)
			if err != nil || day.Year() < 1 {
				return nil, false
			}
			if key == "to" {
				day = day.AddDate(0, 0, 1)
				if start, ok := args["from"].(time.Time); ok && !day.After(start) {
					return nil, false
				}
			}
			args[key] = day
		}
	}
	return args, true
}

func (a accounts) history(c *gin.Context) {
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	args, ok := auditFilters(c)
	if !ok {
		fail(c, 400, "请核对查询条件与起止日期")
		return
	}
	ctx := c.Request.Context()
	const from = ` FROM manager_audit
        WHERE (@result::text='all' OR result=@result)
          AND (@from::timestamptz IS NULL OR at>=@from)
          AND (@to::timestamptz IS NULL OR at<@to)
          AND (@username::text='' OR username=@username)
          AND (@action::text='' OR action=@action)
          AND (@target::text='' OR target=@target)
          AND (@requestId::text='' OR request_id=@requestId)
          AND (@q::text='' OR strpos(lower(username||' '||action||' '||target||' '||reason||' '||request_id),lower(@q))>0)`
	var items []auditEntry
	var total int
	opts := pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}
	err := pgx.BeginTxFunc(ctx, a.db, opts, func(tx pgx.Tx) error {
		if err := tx.QueryRow(ctx, "SELECT count(*)"+from, args).Scan(&total); err != nil {
			return err
		}
		args["size"], args["offset"] = size, offset
		rows, err := tx.Query(ctx, `SELECT id,at,username,action,target,reason,before_value,after_value,request_id,terminal,route,result`+from+" ORDER BY id DESC LIMIT @size OFFSET @offset", args)
		if err != nil {
			return err
		}
		items, err = pgx.CollectRows(rows, pgx.RowToStructByPos[auditEntry])
		return err
	})
	if err != nil {
		internal(c, err)
		return
	}
	// Apply the same display policy to snapshots created before this migration.
	for i := range items {
		row := &items[i]
		row.Target, row.Reason = auditText(row.Target), auditText(row.Reason)
		if row.Before, err = auditSnapshot(row.Before); err != nil {
			internal(c, err)
			return
		}
		if row.After, err = auditSnapshot(row.After); err != nil {
			internal(c, err)
			return
		}
	}
	c.JSON(200, gin.H{"items": items, "total": total})
}
