package main

import (
	"crypto/rand"
	"encoding/base64"
	"net/http"
	"sync"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"
	"golang.org/x/crypto/bcrypt"
)

const (
	cookieName = "gtm_session"
	lifetime   = 8 * time.Hour
)

type principal struct {
	Username string `json:"username"`
	Role     string `json:"role"`
}

func userFor(name string) principal { return principal{Username: name, Role: name} }

type session struct {
	username string
	expires  time.Time
}

// Sessions intentionally do not survive a restart or password rotation.
type sessions struct {
	db     *pgxpool.Pool
	hashes map[string][]byte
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
	hash, known := a.hashes[req.Username]
	if !known {
		hash = a.hashes["viewer"]
	}
	if len(req.Password) > 72 || bcrypt.CompareHashAndPassword(hash, []byte(req.Password)) != nil || !known {
		fail(c, 401, "用户名或密码错误")
		return
	}
	buf := make([]byte, 32)
	if _, err := rand.Read(buf); err != nil {
		internal(c, err)
		return
	}
	if err := record(c.Request.Context(), a.db, req.Username, "登录", "管理端", "", nil); err != nil {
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
	a.active[token] = session{req.Username, now.Add(lifetime)}
	a.mu.Unlock()
	setSession(c, token, int(lifetime.Seconds()))
	c.JSON(200, userFor(req.Username))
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
	c.Set("username", s.username)
	c.Set("role", userFor(s.username).Role)
}
func requireAdmin(c *gin.Context) {
	if c.GetString("role") != "admin" {
		fail(c, 403, "需要管理员权限")
	}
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
