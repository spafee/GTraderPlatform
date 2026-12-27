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
	"funds.read", "funds.write", "funds.export", "review", "report.read", "report.export",
	"monitor.read", "system.write", "audit.read",
}
var viewerPermissions = []string{
	"risk.read",
	"mandates.read", "rates.read",
	"accounts.read", "trades.read", "reference.read", "settlement.read",
	"funds.read", "report.read", "monitor.read",
}

type principal struct {
	Username    string   `json:"username"`
	Role        string   `json:"role"`
	Permissions []string `json:"permissions"`
	AllAccounts bool     `json:"allAccounts"`
	Groups      []string `json:"groups"`
	Accounts    []string `json:"accounts"`
}

func (p principal) Can(permission string) bool {
	if !slices.Contains(accessPermissions, permission) || permission == "audit.read" && !p.AllAccounts {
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
	db     *pgxpool.Pool
	hashes map[string][]byte
}

type grantReader interface {
	QueryRow(context.Context, string, ...any) pgx.Row
}

func sessionDigest(token string) []byte {
	sum := sha256.Sum256([]byte(token))
	return sum[:]
}

func newSessions(db *pgxpool.Pool, admin, viewer string) (*sessions, error) {
	a := &sessions{db: db, hashes: make(map[string][]byte)}
	for name, password := range map[string]string{"admin": admin, "viewer": viewer} {
		h, err := bcrypt.GenerateFromPassword([]byte(password), bcrypt.DefaultCost)
		if err != nil {
			return nil, err
		}
		a.hashes[name] = h
	}
	return a, nil
}

func (a *sessions) resolve(ctx context.Context, db grantReader, name string, login bool) (principal, grantVersion, []byte, error) {
	v := grantVersion{username: name}
	p := principal{Username: name, Role: "operator", Groups: []string{}, Accounts: []string{}}
	if hash, ok := a.hashes[name]; ok {
		p.Role = name
		p.AllAccounts = true
		p.Permissions = viewerPermissions
		if name == "admin" {
			p.Permissions = accessPermissions
		}
		return p, v, hash, nil
	}
	var hash []byte
	err := db.QueryRow(ctx, `
        SELECT u.version,g.name,g.version,r.name,r.version,r.permissions,
               g.all_accounts,g.account_groups,g.account_ids,
               CASE WHEN $2::boolean THEN u.password_hash END
        FROM manager_users u
        JOIN manager_user_groups g ON g.name=u.group_name
        JOIN manager_roles r ON r.name=g.role_name
        WHERE u.username=$1 AND u.enabled`, name, login).
		Scan(&v.userVersion, &v.group, &v.groupVersion, &v.role, &v.roleVersion,
			&p.Permissions, &p.AllAccounts, &p.Groups, &p.Accounts, &hash)
	return p, v, hash, err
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
		hash = a.hashes["viewer"]
	} else if err != nil {
		internal(c, err)
		return
	}
	if bcrypt.CompareHashAndPassword(hash, []byte(req.Password)) != nil || err != nil {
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
