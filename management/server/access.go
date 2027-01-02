package main

import (
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"net/http"
	"regexp"
	"slices"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
)

//go:embed access.sql
var accessSchema string

var usernamePattern = regexp.MustCompile(`^[a-z][a-z0-9_]{2,31}$`)

var accessRequires = map[string]string{
	"risk.read": "trades.read", "risk.write": "risk.read", "risk.liquidate": "risk.read", "platform.run": "monitor.read",
	"mandates.read": "accounts.read", "rates.read": "accounts.read", "mandates.write": "mandates.read", "rates.write": "rates.read",
	"accounts.write": "accounts.read", "accounts.export": "accounts.read", "trades.read": "accounts.read",
	"funds.read": "accounts.read", "funds.write": "funds.read", "funds.submit": "funds.read", "funds.final": "funds.read", "funds.export": "funds.read",
	"reference.export": "reference.read", "reference.write": "reference.read", "system.write": "reference.read",
	"settlement.write": "settlement.read", "settlement.export": "settlement.read", "settlement.correct": "settlement.read", "settlement.republish": "settlement.read", "report.export": "report.read",
}

func registerAccess(r *gin.RouterGroup, a *sessions) {
	admin := r.Group("/access", requireAdmin)
	r.POST("/password", a.changePassword)
	admin.GET("", a.accessOverview)
	admin.PUT("/department", a.changeDepartment)
	admin.POST("/reset-password", a.manageIdentity)
	admin.POST("/lock", a.manageIdentity)
	admin.POST("/account-login", a.accountLogin)
	admin.POST("/revoke", a.revoke)
	for _, kind := range []string{"users", "roles", "groups"} {
		save := func(c *gin.Context) { a.saveAccess(c, kind) }
		admin.POST("/"+kind, save)
		admin.PUT("/"+kind, save)
	}
}

// Whitelisted projections are shared by overview and before/after audit. Never
// serialize request bodies or database credential columns into either output.
const (
	roleView  = `SELECT name,permissions,version FROM manager_roles`
	groupView = `SELECT name,role_name AS role,all_accounts AS "allAccounts",account_groups AS groups,account_ids AS accounts,parameter_markets AS "parameterMarkets",version FROM manager_user_groups`
	userView  = `SELECT username,department,department_version AS "departmentVersion",coalesce(group_name,'') AS "group",enabled,username IN ('admin','viewer') AS builtin,
 version,must_change AS "mustChangePassword",coalesce(account_id,'') AS "accountId",account_run AS "accountRun",locked,
 CASE WHEN locked_until>now() THEN locked_until END AS "lockedUntil",
 CASE WHEN locked_until<=now() THEN 0 ELSE failed_attempts END AS "failedAttempts"
 FROM manager_users`
)

type sessionInfo struct {
	Username  string    `json:"username"`
	StartedAt time.Time `json:"startedAt"`
	ExpiresAt time.Time `json:"expiresAt"`
	Current   bool      `json:"current"`
}

func (a *sessions) accessOverview(c *gin.Context) {
	var roles, groups, users, markets json.RawMessage
	err := a.db.QueryRow(c.Request.Context(), `
        WITH role_list AS (`+roleView+`), group_list AS (`+groupView+`),
        user_list AS (`+userView+`)
        SELECT coalesce((SELECT jsonb_agg(r ORDER BY name) FROM role_list r),'[]'),
               coalesce((SELECT jsonb_agg(g ORDER BY name) FROM group_list g),'[]'),
               (SELECT jsonb_agg(u ORDER BY builtin DESC,username) FROM user_list u),
               coalesce((SELECT jsonb_agg(code ORDER BY code) FROM manager_ops_exchange),'[]')`).Scan(&roles, &groups, &users, &markets)
	if err != nil {
		internal(c, err)
		return
	}
	current, _ := c.Cookie(cookieName)
	rows, err := a.db.Query(c.Request.Context(), `SELECT username,started_at,expires_at,digest=$1 FROM manager_sessions
 WHERE expires_at>clock_timestamp() ORDER BY started_at DESC`, sessionDigest(current))
	if err != nil {
		internal(c, err)
		return
	}
	list, err := pgx.CollectRows(rows, pgx.RowToStructByPos[sessionInfo])
	if err != nil {
		internal(c, err)
		return
	}
	var currentRun string
	if actor(c).DataProfile == "runtime" {
		currentRun, _, _ = runtimeSource()
	}
	c.JSON(200, gin.H{"parameterMarkets": markets, "currentRun": currentRun, "roles": roles, "groups": groups, "users": users, "permissions": accessPermissions, "sessions": list})
}

func (a *sessions) revoke(c *gin.Context) {
	var req struct {
		Username string `json:"username"`
		Reason   string `json:"reason"`
	}
	if !readBody(c, &req) {
		return
	}
	req.Reason = strings.TrimSpace(req.Reason)
	if !usernamePattern.MatchString(req.Username) || req.Username == "admin" || !validText(req.Reason, 200) {
		fail(c, 400, "请指定其他用户并填写下线原因")
		return
	}
	ctx := c.Request.Context()
	if req.Username != "viewer" {
		var exists bool
		if err := a.db.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_users WHERE username=$1)", req.Username).Scan(&exists); err != nil {
			internal(c, err)
			return
		}
		if !exists {
			fail(c, 404, "用户不存在")
			return
		}
	}
	err := a.editIdentity(c, func(ctx context.Context, tx pgx.Tx) error {
		// Bump the grant so an earlier password check cannot issue a session after revocation.
		if _, err := tx.Exec(ctx, "UPDATE manager_users SET version=version+1 WHERE username=$1", req.Username); err != nil {
			return err
		}
		if e := invalidate(ctx, tx, "users", req.Username); e != nil {
			return e
		}
		return audit(ctx, tx, actor(c).Username, "强制下线", req.Username, req.Reason, nil, nil)
	})
	identityResult(c, err)
}

func invalidate(ctx context.Context, tx pgx.Tx, kind, name string) error {
	_, err := tx.Exec(ctx, `DELETE FROM manager_sessions WHERE
 ($1='users' AND username=$2) OR ($1='groups' AND group_name=$2) OR ($1='roles' AND role_name=$2)`, kind, name)
	return err
}

type accessChange struct {
	ParameterMarkets []string `json:"parameterMarkets"`
	Name             string   `json:"name"`
	Permissions      []string `json:"permissions"`
	Role             string   `json:"role"`
	AllAccounts      bool     `json:"allAccounts"`
	Groups           []string `json:"groups"`
	Accounts         []string `json:"accounts"`
	Username         string   `json:"username"`
	Password         string   `json:"password"`
	Enabled          *bool    `json:"enabled"`
	Group            string   `json:"group"`
	Version          int64    `json:"version"`
	Reason           string   `json:"reason"`
}

func accessName(s string) bool {
	return validText(s, 40) && s == strings.TrimSpace(s) && s != "admin" && s != "viewer" && s != "operator"
}

func uniqueValid(items []string, valid func(string) bool) bool {
	seen := map[string]bool{}
	for _, s := range items {
		if seen[s] || !valid(s) {
			return false
		}
		seen[s] = true
	}
	return true
}

func accessPasswordValid(s string) bool {
	return utf8.RuneCountInString(s) >= 12 && len(s) <= 72 &&
		strings.IndexFunc(s, unicode.IsLetter) >= 0 && strings.IndexFunc(s, unicode.IsDigit) >= 0 &&
		strings.IndexFunc(s, unicode.IsSpace) < 0 && strings.IndexFunc(s, unicode.IsControl) < 0
}

func (in *accessChange) validate(kind string) string {
	in.Reason = strings.TrimSpace(in.Reason)
	if !validText(in.Reason, 200) {
		return "请填写 1–200 字操作原因"
	}
	hasUser := in.Username != "" || in.Password != "" || in.Enabled != nil || in.Group != ""
	hasScope := in.ParameterMarkets != nil || in.Role != "" || in.AllAccounts || in.Groups != nil || in.Accounts != nil
	switch kind {
	case "roles":
		if hasUser || hasScope || !accessName(in.Name) || len(in.Permissions) == 0 ||
			!uniqueValid(in.Permissions, func(s string) bool { return slices.Contains(accessPermissions, s) }) {
			return "请核对角色名称和权限列表"
		}
		if slices.Contains(in.Permissions, "risk.read") && !slices.Contains(in.Permissions, "funds.read") {
			return "风险查询需要资金查询权限"
		}
		if slices.Contains(in.Permissions, "funds.write") && slices.Contains(in.Permissions, "funds.submit") {
			return "普通资金办理与分级经办只能选择一项"
		}
		if slices.Contains(in.Permissions, "funds.final") && !slices.Contains(in.Permissions, "review") {
			return "资金终审需要业务复核权限"
		}
		for _, p := range in.Permissions {
			if dep, ok := accessRequires[p]; ok && !slices.Contains(in.Permissions, dep) {
				return p + " 需要 " + dep
			}
		}
	case "groups":
		if hasUser || in.Permissions != nil || !accessName(in.Name) || !accessName(in.Role) {
			return "请核对用户组名称和角色"
		}
		if in.AllAccounts != (len(in.Groups)+len(in.Accounts) == 0) || !uniqueValid(in.Groups, validGroup) || !uniqueValid(in.Accounts, idPattern.MatchString) {
			return "请选择全部账户或指定有效的账户组、账户编号"
		}
		if !uniqueValid(in.ParameterMarkets, opsCode.MatchString) {
			return "请核对市场参数范围"
		}
		if in.Groups == nil {
			in.Groups = []string{}
		}
		if in.Accounts == nil {
			in.Accounts = []string{}
		}
	case "users":
		if hasScope || in.Name != "" || in.Permissions != nil || !accessName(in.Username) || !usernamePattern.MatchString(in.Username) || !accessName(in.Group) || in.Enabled == nil {
			return "请核对用户名、用户组和启用状态"
		}
		if (in.Version == 0 || in.Password != "") && !accessPasswordValid(in.Password) {
			return passwordRule
		}
	}
	return ""
}

var errParameterMarket = errors.New("invalid parameter market")
var errAccessScope = errors.New("audit scope")
var errAccessParent = errors.New("missing parent or account")

func (a *sessions) saveAccess(c *gin.Context, kind string) {
	if actor(c).DataProfile == "runtime" && runtimeDay == "" {
		fail(c, 403, "运行核账仅支持单户登录管理")
		return
	}
	var in accessChange
	if !readBody(c, &in) {
		return
	}
	if in.Version < 0 || (in.Version == 0) != (c.Request.Method == http.MethodPost) {
		fail(c, 400, "请核对操作和版本")
		return
	}
	if msg := in.validate(kind); msg != "" {
		fail(c, 400, msg)
		return
	}
	var hash []byte
	if in.Password != "" {
		var err error
		if strings.Contains(in.Reason, in.Password) {
			fail(c, 400, "请勿在原因中填写密码")
			return
		}
		hash, err = a.replacement(c.Request.Context(), in.Username, in.Version, in.Password)
		if err != nil {
			identityResult(c, err)
			return
		}
		in.Password = ""
	}
	key := in.Name
	if kind == "users" {
		key = in.Username
	}
	err := a.editIdentity(c, func(ctx context.Context, tx pgx.Tx) error {
		// Serialize infrequent authorization edits across all three tables so
		// simultaneous role and scope changes cannot bypass their joint checks.
		if _, err := tx.Exec(ctx, "LOCK TABLE manager_roles,manager_user_groups,manager_users IN SHARE ROW EXCLUSIVE MODE"); err != nil {
			return err
		}
		if e := in.save(ctx, tx, actor(c).Username, kind, key, hash); e != nil {
			return e
		}
		return invalidate(ctx, tx, kind, key)
	})
	var pg *pgconn.PgError
	switch {
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 401, "请重新登录")
	case errors.Is(err, errParameterMarket):
		fail(c, 400, "市场参数范围包含未登记的交易所")
	case errors.Is(err, errAccessScope):
		fail(c, 400, "操作日志权限需要全部账户和全部市场参数范围")
	case errors.Is(err, errAccessParent) || errors.As(err, &pg) && pg.Code == "23503":
		fail(c, 400, "角色、用户组、账户组或指定账户不存在")
	case errors.Is(err, errVersion) || errors.As(err, &pg) && pg.Code == "23505":
		fail(c, 409, "记录已存在或版本已变更，请刷新核对")
	case err != nil:
		internal(c, err)
	default:
		c.JSON(200, gin.H{"ok": true})
	}
}

func (in *accessChange) save(ctx context.Context, tx pgx.Tx, admin, kind, key string, hash []byte) error {
	var action, view, stmt string
	var args []any
	creating := in.Version == 0
	field := "name"
	switch kind {
	case "roles":
		if slices.Contains(in.Permissions, "audit.read") {
			var restricted bool
			err := tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_user_groups WHERE role_name=$1 AND (NOT all_accounts OR cardinality(parameter_markets)>0))", key).Scan(&restricted)
			if err != nil {
				return err
			}
			if restricted {
				return errAccessScope
			}
		}
		action, view = "角色", roleView
		args = []any{key, in.Permissions}
		if creating {
			stmt = "INSERT INTO manager_roles(name,permissions) VALUES($1,$2)"
		} else {
			stmt = "UPDATE manager_roles SET permissions=$2,version=version+1 WHERE name=$1"
		}
	case "groups":
		var auditAccess bool
		var count, groupCount int
		err := tx.QueryRow(ctx, `
            SELECT 'audit.read'=ANY(permissions),
                   (SELECT count(*) FROM manager_accounts WHERE id=ANY($2::text[])),
                   (SELECT count(*) FROM manager_account_groups WHERE name=ANY($3::text[]))
            FROM manager_roles WHERE name=$1`, in.Role, in.Accounts, in.Groups).Scan(&auditAccess, &count, &groupCount)
		if errors.Is(err, pgx.ErrNoRows) {
			return errAccessParent
		}
		if err != nil {
			return err
		}
		if count != len(in.Accounts) || groupCount != len(in.Groups) {
			return errAccessParent
		}
		// An older editor may not send the field. Never widen such an edit.
		if in.ParameterMarkets == nil {
			in.ParameterMarkets = []string{}
			if !creating {
				err = tx.QueryRow(ctx, "SELECT parameter_markets FROM manager_user_groups WHERE name=$1", key).Scan(&in.ParameterMarkets)
				if errors.Is(err, pgx.ErrNoRows) {
					return errVersion
				}
				if err != nil {
					return err
				}
			}
		}
		var markets int
		if err = tx.QueryRow(ctx, "SELECT count(*) FROM manager_ops_exchange WHERE code=ANY($1::text[])", in.ParameterMarkets).Scan(&markets); err != nil {
			return err
		}
		if markets != len(in.ParameterMarkets) {
			return errParameterMarket
		}
		if auditAccess && (!in.AllAccounts || markets > 0) {
			return errAccessScope
		}
		action, view = "用户组", groupView
		args = []any{key, in.Role, in.AllAccounts, in.Groups, in.Accounts, in.ParameterMarkets}
		if creating {
			stmt = "INSERT INTO manager_user_groups(name,role_name,all_accounts,account_groups,account_ids,parameter_markets) VALUES($1,$2,$3,$4,$5,$6)"
		} else {
			stmt = `UPDATE manager_user_groups SET role_name=$2,all_accounts=$3,account_groups=$4,
                account_ids=$5,parameter_markets=$6,version=version+1 WHERE name=$1`
		}
	case "users":
		action, view, field = "管理用户", userView, "username"
		args = []any{key, in.Group, *in.Enabled, hash}
		if creating {
			stmt = "INSERT INTO manager_users(username,group_name,enabled,password_hash,must_change) VALUES($1,$2,$3,$4,true)"
		} else {
			if hash != nil {
				action += "并重置密码"
			}
			stmt = `UPDATE manager_users SET group_name=$2,enabled=$3,password_hash=coalesce($4,password_hash),
                must_change=must_change OR $4::bytea IS NOT NULL,
                failed_attempts=CASE WHEN $4::bytea IS NOT NULL THEN 0 ELSE failed_attempts END,
                locked_until=CASE WHEN $4::bytea IS NULL THEN locked_until END,
                version=version+1 WHERE username=$1 AND group_name IS NOT NULL`
		}
	}
	snapshot := "SELECT to_jsonb(v),version FROM (" + view + ") v WHERE " + field + "=$1"
	var before, after json.RawMessage
	var version int64
	if creating {
		action = "新增" + action
	} else {
		action = "修改" + action
		err := tx.QueryRow(ctx, snapshot, key).Scan(&before, &version)
		if errors.Is(err, pgx.ErrNoRows) {
			return errVersion
		}
		if err != nil {
			return err
		}
		if version != in.Version {
			return errVersion
		}
	}
	if tag, err := tx.Exec(ctx, stmt, args...); err != nil {
		return err
	} else if tag.RowsAffected() != 1 {
		return errVersion
	}
	if err := tx.QueryRow(ctx, snapshot, key).Scan(&after, &version); err != nil {
		return err
	}
	return audit(ctx, tx, admin, action, key, in.Reason, before, after)
}

// Department is descriptive. Its revision must not invalidate the grant
// revision used by existing sessions or allow editing any authorization.
func (a *sessions) changeDepartment(c *gin.Context) {
	if actor(c).DataProfile == "runtime" && runtimeDay == "" {
		fail(c, 403, "运行核账仅支持单户登录管理")
		return
	}
	var in struct {
		Username   string  `json:"username"`
		Department *string `json:"department"`
		Version    *int64  `json:"version"`
		Reason     string  `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	if !usernamePattern.MatchString(in.Username) || !accessName(in.Username) || in.Version == nil || *in.Version < 0 || in.Department == nil || !validText(in.Reason, 200) {
		fail(c, 400, "请核对管理用户、部门、版本及操作原因")
		return
	}
	next := *in.Department
	if next != "" && (!validText(next, 40) || strings.TrimSpace(next) != next) {
		fail(c, 400, "部门名称限 40 字，首尾不能有空格")
		return
	}
	err := a.editIdentity(c, func(ctx context.Context, tx pgx.Tx) error {
		var previous string
		err := tx.QueryRow(ctx, `SELECT department FROM manager_users WHERE username=$1 AND group_name IS NOT NULL AND department_version=$2 FOR UPDATE`, in.Username, *in.Version).Scan(&previous)
		if errors.Is(err, pgx.ErrNoRows) {
			return errVersion
		}
		if err != nil {
			return err
		}
		if previous == next {
			return errVersion
		}
		if _, err = tx.Exec(ctx, `UPDATE manager_users SET department=$2, department_version=department_version+1 WHERE username=$1`, in.Username, next); err != nil {
			return err
		}
		return audit(ctx, tx, actor(c).Username, "调整管理用户部门", in.Username, in.Reason, gin.H{"department": previous, "departmentVersion": *in.Version}, gin.H{"department": next, "departmentVersion": *in.Version + 1})
	})
	identityResult(c, err)
}
