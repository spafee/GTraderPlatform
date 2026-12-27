package main

import (
	"context"
	"crypto/rand"
	"encoding/base64"
	"errors"
	"net/http"
	"slices"
	"sync"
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
type session struct {
	grantVersion
	started, expires time.Time
}

type sessions struct {
	db     *pgxpool.Pool
	hashes map[string][]byte
	// Do not issue a local session between committing a role change and
	// expiring its old sessions. Never hold mu during database calls.
	edit   sync.RWMutex
	mu     sync.Mutex
	active map[string]session
}

func newSessions(db *pgxpool.Pool, admin, viewer string) (*sessions, error) {
	a := &sessions{db: db, active: make(map[string]session), hashes: make(map[string][]byte)}
	for name, password := range map[string]string{"admin": admin, "viewer": viewer} {
		h, err := bcrypt.GenerateFromPassword([]byte(password), bcrypt.DefaultCost)
		if err != nil {
			return nil, err
		}
		a.hashes[name] = h
	}
	return a, nil
}

func (a *sessions) resolve(ctx context.Context, name string, login bool) (principal, grantVersion, []byte, error) {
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
	err := a.db.QueryRow(ctx, `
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
	p, v, hash, err := a.resolve(ctx, req.Username, true)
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
	a.edit.RLock()
	defer a.edit.RUnlock()
	// An administrator may have disabled the user or reset their password
	// during bcrypt verification. Issue a session only for that exact grant.
	if p.Role == "operator" {
		_, fresh, _, err := a.resolve(ctx, req.Username, false)
		if err != nil && !errors.Is(err, pgx.ErrNoRows) {
			internal(c, err)
			return
		}
		if err != nil || fresh != v {
			fail(c, 401, "授权已变更，请重新登录")
			return
		}
	}
	buf := make([]byte, 32)
	if _, err := rand.Read(buf); err != nil {
		internal(c, err)
		return
	}
	if err := record(ctx, a.db, req.Username, "登录", "管理端", "", nil); err != nil {
		internal(c, err)
		return
	}
	token := base64.RawURLEncoding.EncodeToString(buf)
	old, _ := c.Cookie(cookieName)
	now := time.Now()
	a.mu.Lock()
	for id, s := range a.active {
		if id == old || !now.Before(s.expires) {
			delete(a.active, id)
		}
	}
	a.active[token] = session{v, now, now.Add(lifetime)}
	a.mu.Unlock()
	setSession(c, token, int(lifetime.Seconds()))
	c.JSON(200, p)
}

func (a *sessions) authenticate(c *gin.Context) {
	token, _ := c.Cookie(cookieName)
	a.mu.Lock()
	s, ok := a.active[token]
	a.mu.Unlock()
	if !ok || !time.Now().Before(s.expires) {
		fail(c, 401, "请重新登录")
		return
	}
	p, v, _, err := a.resolve(c.Request.Context(), s.username, false)
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		internal(c, err)
		return
	}
	a.mu.Lock()
	_, active := a.active[token]
	if err != nil || s.grantVersion != v || !time.Now().Before(s.expires) {
		delete(a.active, token)
		active = false
	}
	a.mu.Unlock()
	if !active {
		fail(c, 401, "授权已变更，请重新登录")
		return
	}
	c.Set("username", p.Username)
	c.Set("role", p.Role)
	c.Set("principal", p)
}

func (a *sessions) logout(c *gin.Context) {
	token, _ := c.Cookie(cookieName)
	a.mu.Lock()
	delete(a.active, token)
	a.mu.Unlock()
	setSession(c, "", -1)
	if err := record(c.Request.Context(), a.db, c.GetString("username"), "退出", "管理端", "", nil); err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{"ok": true})
}
