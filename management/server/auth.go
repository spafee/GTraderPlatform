package main

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"errors"
	"net/http"
	"slices"
	"time"

	"gtrader/manager/internal/archivefeed"
	"gtrader/manager/internal/uatorders"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"golang.org/x/crypto/bcrypt"
)

const (
	cookieName = "gtm_session"
	lifetime   = 8 * time.Hour
)

var accessPermissions = []string{
	"risk.read", "risk.write", "risk.liquidate", "platform.run",
	"mandates.read", "mandates.write", "rates.read", "rates.write",
	"accounts.read", "accounts.write", "accounts.export", "trades.read",
	"reference.read", "reference.write", "reference.export", "settlement.read", "settlement.write", "settlement.export", "settlement.correct", "settlement.republish",
	"funds.read", "funds.write", "funds.submit", "funds.final", "funds.export", "review", "report.read", "report.export",
	"monitor.read", "system.write", "audit.read",
}
var viewerPermissions = []string{
	"risk.read",
	"mandates.read", "rates.read",
	"accounts.read", "trades.read", "reference.read", "settlement.read",
	"funds.read", "report.read", "monitor.read",
}

type principal struct {
	ParameterMarkets   []string `json:"parameterMarkets,omitempty"`
	AutoSettlement     bool     `json:"autoSettlement,omitempty"`
	ArchiveHosts       []string `json:"archiveHosts,omitempty"`
	UATOrders          bool     `json:"uatOrders,omitempty"`
	RunAccount         bool     `json:"runAccount,omitempty"`
	BusinessDay        string   `json:"businessDay,omitempty"`
	DataProfile        string   `json:"dataProfile,omitempty"`
	MustChangePassword bool     `json:"mustChangePassword"`
	Username           string   `json:"username"`
	Role               string   `json:"role"`
	Permissions        []string `json:"permissions"`
	AllAccounts        bool     `json:"allAccounts"`
	Groups             []string `json:"groups"`
	Accounts           []string `json:"accounts"`
}

func (p principal) Can(permission string) bool {
	if !slices.Contains(accessPermissions, permission) || permission == "audit.read" && (!p.AllAccounts || len(p.ParameterMarkets) > 0) {
		return false
	}
	return p.Role == "admin" || slices.Contains(p.Permissions, permission)
}

func actor(c *gin.Context) principal {
	v, _ := c.Get("principal")
	p, _ := v.(principal)
	return p
}
func require(permission string) gin.HandlerFunc {
	return func(c *gin.Context) {
		if !actor(c).Can(permission) {
			fail(c, http.StatusForbidden, "没有此操作的权限")
		}
	}
}
func requireAdmin(c *gin.Context) {
	if actor(c).Role != "admin" {
		fail(c, http.StatusForbidden, "需要管理员权限")
	}
}

// Each operator has exactly one user group and one inherited role. Session
// grants may only match their original versions, never silently expand.
type grantVersion struct {
	username, group, role                  string
	userVersion, groupVersion, roleVersion int64
}
type sessions struct {
	factor    factorStore
	batchRoot string
	feeds     map[string]*archivefeed.Source
	uat       *uatorders.Batch
	db        *pgxpool.Pool
	dummyHash []byte
}

type grantReader interface {
	QueryRow(context.Context, string, ...any) pgx.Row
}

func sessionDigest(token string) []byte {
	sum := sha256.Sum256([]byte(token))
	return sum[:]
}

func newSessions(db *pgxpool.Pool, admin, viewer string) (*sessions, error) {
	batch, err := configuredUAT()
	if err != nil {
		return nil, err
	}
	feeds, err := configuredFeeds()
	if err != nil {
		return nil, err
	}
	root, err := configuredBatchRoot(feeds)
	if err != nil {
		return nil, err
	}
	factor, err := loadFactorStore()
	if err != nil {
		return nil, err
	}
	a := &sessions{factor: factor, db: db, uat: batch, feeds: feeds, batchRoot: root}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	for name, password := range map[string]string{"admin": admin, "viewer": viewer} {
		h, err := bcrypt.GenerateFromPassword([]byte(password), bcrypt.DefaultCost)
		if err != nil {
			return nil, err
		}
		// Environment credentials bootstrap the two builtins only. A second
		// replica or restart must never undo an operator's password change.
		if _, err = db.Exec(ctx, `INSERT INTO manager_users(username,password_hash,enabled)
          VALUES($1,$2,true) ON CONFLICT(username) DO NOTHING`, name, h); err != nil {
			return nil, err
		}
		a.dummyHash = h
	}
	return a, nil
}

func (a *sessions) resolve(ctx context.Context, db grantReader, name string, login bool) (principal, grantVersion, []byte, error) {
	v := grantVersion{username: name}
	p := principal{Username: name, Role: "operator", Groups: []string{}, Accounts: []string{}}
	var hash []byte
	mode, err := profile()
	if err != nil {
		return p, v, nil, err
	}
	p.DataProfile = mode
	if mode == "runtime" {
		p.BusinessDay = runtimeDay
	}
	var account, accountRun string
	var throttled bool
	err = db.QueryRow(ctx, `
 SELECT u.version,coalesce(g.name,''),coalesce(g.version,0),coalesce(r.name,''),coalesce(r.version,0),
 r.permissions,coalesce(g.all_accounts,false),coalesce(g.account_groups,'{}'),coalesce(g.account_ids,'{}'),coalesce(g.parameter_markets,'{}'),
 coalesce(u.account_id,''),u.account_run,u.must_change,coalesce(u.locked_until>clock_timestamp(),false),
 CASE WHEN $2::boolean THEN u.password_hash END
 FROM manager_users u
 LEFT JOIN manager_user_groups g ON g.name=u.group_name
 LEFT JOIN manager_roles r ON r.name=g.role_name
 WHERE u.username=$1 AND u.enabled AND NOT u.locked`, name, login).
		Scan(&v.userVersion, &v.group, &v.groupVersion, &v.role, &v.roleVersion, &p.Permissions,
			&p.AllAccounts, &p.Groups, &p.Accounts, &p.ParameterMarkets, &account, &accountRun, &p.MustChangePassword, &throttled, &hash)
	if err != nil {
		return p, v, nil, err
	}
	if login && throttled {
		return p, v, nil, errThrottled
	}
	switch {
	case name == "admin" || name == "viewer":
		p.Role = name
		p.AllAccounts = true
		p.Permissions = viewerPermissions
		if name == "admin" {
			p.Permissions = accessPermissions
			if !p.MustChangePassword && mode == "runtime" {
				p.ArchiveHosts = a.feedNames()
				p.AutoSettlement = a.batchRoot != ""
			}
			p.UATOrders = a.uat != nil && !p.MustChangePassword
		}
	case account != "":
		// An account number can be reused by unrelated observation runs.
		if mode == "runtime" {
			p.RunAccount = true
			run, _, ok := runtimeSource()
			if !ok || accountRun != run {
				return p, v, nil, pgx.ErrNoRows
			}
		} else if accountRun != "" {
			return p, v, nil, pgx.ErrNoRows
		}
		p.Accounts = []string{account}
		p.Permissions = []string{"accounts.read", "trades.read", "funds.read"}
	case (mode == "runtime" && runtimeDay == "") || v.role == "":
		return p, v, nil, pgx.ErrNoRows
	}
	return p, v, hash, nil
}

func setSession(c *gin.Context, token string, age int) {
	http.SetCookie(c.Writer, &http.Cookie{
		Name: cookieName, Value: token, Path: "/api", MaxAge: age,
		HttpOnly: true, Secure: c.Request.TLS != nil, SameSite: http.SameSiteStrictMode,
	})
}

func (a *sessions) login(c *gin.Context) {
	var req struct {
		Username string `json:"username"`
		Password string `json:"password"`
		Code     string `json:"code"`
	}
	if !readBody(c, &req) {
		return
	}
	if !usernamePattern.MatchString(req.Username) || len(req.Password) > 72 {
		fail(c, 401, "用户名或密码错误")
		return
	}
	ctx := c.Request.Context()
	p, v, hash, err := a.resolve(ctx, a.db, req.Username, true)
	if errors.Is(err, pgx.ErrNoRows) {
		hash = a.dummyHash
	} else if errors.Is(err, errThrottled) {
		throttle(c)
		return
	} else if err != nil {
		internal(c, err)
		return
	}
	if bcrypt.CompareHashAndPassword(hash, []byte(req.Password)) != nil || err != nil {
		if err == nil && !a.recordFailure(c, v) {
			return
		}
		fail(c, 401, "用户名或密码错误")
		return
	}
	buf := make([]byte, 32)
	if _, err = rand.Read(buf); err != nil {
		internal(c, err)
		return
	}
	token := base64.RawURLEncoding.EncodeToString(buf)
	old, _ := c.Cookie(cookieName)
	// Only issue after verifying the same grant under the edit lock. No
	// password hashing or HTTP processing in this short transaction.
	err = pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		if _, e := tx.Exec(ctx, sessionLock); e != nil {
			return e
		}
		_, fresh, _, e := a.resolve(ctx, tx, req.Username, false)
		if e != nil {
			return e
		}
		if fresh != v {
			return pgx.ErrNoRows
		}
		if e = a.factor.verify(ctx, tx, req.Username, req.Code, false); e != nil {
			return e
		}
		if e = clearFailures(ctx, tx, v); e != nil {
			return e
		}
		if _, e = tx.Exec(ctx, "DELETE FROM manager_sessions WHERE digest=$1 OR expires_at<=now()", sessionDigest(old)); e != nil {
			return e
		}
		if _, e = tx.Exec(ctx, `INSERT INTO manager_sessions(digest,username,group_name,role_name,user_version,group_version,role_version,started_at,expires_at)
 VALUES($1,$2,$3,$4,$5,$6,$7,now(),now()+$8::bigint*interval '1 second')`,
			sessionDigest(token), v.username, v.group, v.role, v.userVersion, v.groupVersion, v.roleVersion, int64(lifetime/time.Second)); e != nil {
			return e
		}
		return audit(ctx, tx, req.Username, "登录", "管理端", "", nil, nil)
	})
	if errors.Is(err, errFactorKey) {
		fail(c, 503, "动态口令服务不可用")
		return
	}
	if errors.Is(err, errFactor) {
		if a.recordFailure(c, v) {
			fail(c, 401, "请核对动态口令，已使用的口令不能重复登录")
		}
		return
	}
	if errors.Is(err, errThrottled) {
		throttle(c)
		return
	}
	if errors.Is(err, pgx.ErrNoRows) {
		fail(c, 401, "授权已变更，请重新登录")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	setSession(c, token, int(lifetime.Seconds()))
	c.JSON(200, p)
}

const sessionLock = "LOCK TABLE manager_sessions IN SHARE ROW EXCLUSIVE MODE"

func (a *sessions) checkSession(ctx context.Context, token string) (principal, error) {
	var s grantVersion
	if len(token) != 43 {
		return principal{}, pgx.ErrNoRows
	}
	err := a.db.QueryRow(ctx, `SELECT username,group_name,role_name,user_version,group_version,role_version
 FROM manager_sessions WHERE digest=$1 AND expires_at>clock_timestamp()`, sessionDigest(token)).Scan(&s.username, &s.group, &s.role, &s.userVersion, &s.groupVersion, &s.roleVersion)
	if err != nil {
		return principal{}, err
	}
	p, v, _, err := a.resolve(ctx, a.db, s.username, false)
	if err != nil {
		return principal{}, err
	}
	if v != s {
		return principal{}, pgx.ErrNoRows
	}
	return p, nil
}

func (a *sessions) authenticate(c *gin.Context) {
	token, _ := c.Cookie(cookieName)
	p, err := a.checkSession(c.Request.Context(), token)
	if errors.Is(err, pgx.ErrNoRows) {
		fail(c, 401, "请重新登录")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	c.Set("username", p.Username)
	c.Set("role", p.Role)
	c.Set("principal", p)
	if p.MustChangePassword {
		switch c.FullPath() {
		case "/api/me", "/api/logout", "/api/password":
		default:
			fail(c, 403, "请先修改初始密码")
		}
	}
}

func (a *sessions) logout(c *gin.Context) {
	token, _ := c.Cookie(cookieName)
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		if _, e := tx.Exec(ctx, "DELETE FROM manager_sessions WHERE digest=$1", sessionDigest(token)); e != nil {
			return e
		}
		return audit(ctx, tx, c.GetString("username"), "退出", "管理端", "", nil, nil)
	})
	if err != nil {
		internal(c, err)
		return
	}
	setSession(c, "", -1)
	c.JSON(200, gin.H{"ok": true})
}
