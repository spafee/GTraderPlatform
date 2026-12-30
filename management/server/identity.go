package main

import (
	"context"
	"errors"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"golang.org/x/crypto/bcrypt"
)

var errThrottled = errors.New("temporarily locked")
var errSamePassword = errors.New("password unchanged")

const passwordRule = "密码至少 12 个字符且不超过 72 字节，应包含字母和数字，不含空白或控制字符"

func throttle(c *gin.Context) { fail(c, 429, "尝试过多，请稍后重试或联系管理员解锁") }

// Increment in the database across replicas. A stale failure cannot count
// against a newly reset password, nor can it extend an active cooldown.
func (a *sessions) recordFailure(c *gin.Context, v grantVersion) bool {
	var blocked bool
	err := a.db.QueryRow(c.Request.Context(), `
 UPDATE manager_users SET
   failed_attempts=CASE WHEN locked_until IS NOT NULL THEN 1 ELSE failed_attempts+1 END,
   locked_until=CASE WHEN locked_until IS NULL AND failed_attempts>=4 THEN clock_timestamp()+interval '15 minutes' END
 WHERE username=$1 AND version=$2 AND (locked_until IS NULL OR locked_until<=clock_timestamp())
 RETURNING locked_until IS NOT NULL`, v.username, v.userVersion).Scan(&blocked)
	if errors.Is(err, pgx.ErrNoRows) || blocked {
		throttle(c)
		return false
	}
	if err != nil {
		internal(c, err)
		return false
	}
	return true
}

// Re-check after bcrypt and under the issuance lock. A competing attempt
// might have reached the failure threshold while the digest was checked.
func clearFailures(ctx context.Context, tx pgx.Tx, v grantVersion) error {
	tag, err := tx.Exec(ctx, `UPDATE manager_users SET failed_attempts=0,locked_until=NULL
 WHERE username=$1 AND version=$2 AND (locked_until IS NULL OR locked_until<=clock_timestamp())`, v.username, v.userVersion)
	if err == nil && tag.RowsAffected() != 1 {
		return errThrottled
	}
	return err
}

// Every identity edit revalidates the actor's session after acquiring the
// same lock as login. Password hashing always runs outside the transaction.
func (a *sessions) editIdentity(c *gin.Context, fn func(context.Context, pgx.Tx) error) error {
	ctx := c.Request.Context()
	token, _ := c.Cookie(cookieName)
	return pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		if _, err := tx.Exec(ctx, sessionLock); err != nil {
			return err
		}
		var active bool
		if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_sessions WHERE digest=$1 AND username=$2 AND expires_at>clock_timestamp())`, sessionDigest(token), actor(c).Username).Scan(&active); err != nil {
			return err
		}
		if !active {
			return pgx.ErrNoRows
		}
		return fn(ctx, tx)
	})
}

func identityResult(c *gin.Context, err error) {
	var pg *pgconn.PgError
	switch {
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 401, "请重新登录")
	case errors.Is(err, errThrottled):
		throttle(c)
	case errors.Is(err, errSamePassword):
		fail(c, 400, "新密码不能与原密码相同")
	case errors.Is(err, errAccessParent):
		fail(c, 400, "指定账户不存在")
	case errors.Is(err, errVersion) || errors.As(err, &pg) && pg.Code == "23505":
		fail(c, 409, "用户名或账户已绑定，或版本已变更，请刷新核对")
	case err != nil:
		internal(c, err)
	default:
		c.JSON(200, gin.H{"ok": true})
	}
}

func (a *sessions) changePassword(c *gin.Context) {
	var in struct {
		CurrentPassword string `json:"currentPassword"`
		NewPassword     string `json:"newPassword"`
	}
	if !readBody(c, &in) {
		return
	}
	if !accessPasswordValid(in.NewPassword) {
		fail(c, 400, passwordRule)
		return
	}
	name := actor(c).Username
	_, v, h, err := a.resolve(c.Request.Context(), a.db, name, true)
	if err != nil {
		identityResult(c, err)
		return
	}
	if len(in.CurrentPassword) > 72 || bcrypt.CompareHashAndPassword(h, []byte(in.CurrentPassword)) != nil {
		if a.recordFailure(c, v) {
			fail(c, 400, "原密码错误")
		}
		return
	}
	if in.CurrentPassword == in.NewPassword {
		identityResult(c, errSamePassword)
		return
	}
	hash, err := bcrypt.GenerateFromPassword([]byte(in.NewPassword), bcrypt.DefaultCost)
	if err != nil {
		internal(c, err)
		return
	}
	err = a.editIdentity(c, func(ctx context.Context, tx pgx.Tx) error {
		if err := clearFailures(ctx, tx, v); err != nil {
			return err
		}
		return updateIdentity(ctx, tx, name, name, v.userVersion, "修改本人密码", "", hash, false, nil)
	})
	if err == nil {
		setSession(c, "", -1)
	}
	identityResult(c, err)
}

func updateIdentity(ctx context.Context, tx pgx.Tx, who, name string, version int64, action, reason string, hash []byte, mustChange bool, locked *bool) error {
	tag, err := tx.Exec(ctx, `UPDATE manager_users SET version=version+1,
 password_hash=coalesce($3,password_hash),must_change=CASE WHEN $3::bytea IS NULL THEN must_change ELSE $4 END,
 locked=coalesce($5,locked),failed_attempts=0,locked_until=NULL
 WHERE username=$1 AND version=$2`, name, version, hash, mustChange, locked)
	if err != nil {
		return err
	}
	if tag.RowsAffected() != 1 {
		return errVersion
	}
	if err = invalidate(ctx, tx, "users", name); err != nil {
		return err
	}
	return audit(ctx, tx, who, action, name, reason, nil, gin.H{"version": version + 1})
}

func (a *sessions) replacement(ctx context.Context, name string, version int64, password string) ([]byte, error) {
	if version > 0 {
		var old []byte
		err := a.db.QueryRow(ctx, "SELECT password_hash FROM manager_users WHERE username=$1 AND version=$2", name, version).Scan(&old)
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, errVersion
		}
		if err != nil {
			return nil, err
		}
		if bcrypt.CompareHashAndPassword(old, []byte(password)) == nil {
			return nil, errSamePassword
		}
	}
	return bcrypt.GenerateFromPassword([]byte(password), bcrypt.DefaultCost)
}

func (a *sessions) manageIdentity(c *gin.Context) {
	var in struct {
		Username    string `json:"username"`
		Version     int64  `json:"version"`
		NewPassword string `json:"newPassword"`
		Locked      *bool  `json:"locked"`
		Reason      string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	if !usernamePattern.MatchString(in.Username) || in.Username == actor(c).Username || in.Version < 1 || !validText(in.Reason, 200) {
		fail(c, 400, "请核对其他用户名、版本和操作原因")
		return
	}
	action := "重置平台密码"
	var hash []byte
	if c.FullPath() == "/api/access/lock" {
		if in.Locked == nil || in.NewPassword != "" {
			fail(c, 400, "请指定锁定状态")
			return
		}
		action = "解锁平台用户"
		if *in.Locked {
			action = "锁定平台用户"
		}
	} else {
		if in.Locked != nil || !accessPasswordValid(in.NewPassword) || strings.Contains(in.Reason, in.NewPassword) {
			fail(c, 400, passwordRule+"，请勿在原因中填写密码")
			return
		}
		var err error
		hash, err = a.replacement(c.Request.Context(), in.Username, in.Version, in.NewPassword)
		if err != nil {
			identityResult(c, err)
			return
		}
	}
	err := a.editIdentity(c, func(ctx context.Context, tx pgx.Tx) error {
		return updateIdentity(ctx, tx, actor(c).Username, in.Username, in.Version, action, in.Reason, hash, true, in.Locked)
	})
	identityResult(c, err)
}

func (a *sessions) accountLogin(c *gin.Context) {
	var in struct {
		Account  string `json:"accountId"`
		Run      string `json:"accountRun"`
		Username string `json:"username"`
		Password string `json:"password"`
		Reason   string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	n, e := strconv.ParseUint(in.Account, 10, 64)
	if e != nil || n == 0 || !usernamePattern.MatchString(in.Username) || !accessName(in.Username) || !validText(in.Reason, 200) {
		fail(c, 400, "请核对账户、用户名和操作原因")
		return
	}
	if !accessPasswordValid(in.Password) || strings.Contains(in.Reason, in.Password) {
		fail(c, 400, passwordRule+"，请勿在原因中填写密码")
		return
	}
	hash, err := a.replacement(c.Request.Context(), in.Username, 0, in.Password)
	if err != nil {
		internal(c, err)
		return
	}
	err = a.editIdentity(c, func(ctx context.Context, tx pgx.Tx) error {
		var exists bool
		mode, err := profile()
		if err != nil {
			return err
		}
		var run string
		if mode == "runtime" {
			var ok bool
			run, _, ok = runtimeSource()
			if !ok {
				return errAccessParent
			}
			err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_v2_proofs WHERE run=$1 AND kind='funds' AND line>0 AND account=$2)`, run, in.Account).Scan(&exists)
		} else {
			err = tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_accounts WHERE id=$1)", in.Account).Scan(&exists)
		}
		if err != nil {
			return err
		}
		if run != in.Run {
			return errVersion
		}
		if !exists {
			return errAccessParent
		}
		if _, err = tx.Exec(ctx, `INSERT INTO manager_users(username,password_hash,enabled,account_id,must_change,account_run) VALUES($1,$2,true,$3,true,$4)`, in.Username, hash, in.Account, run); err != nil {
			return err
		}
		return audit(ctx, tx, actor(c).Username, "绑定账户平台登录", in.Username, in.Reason, nil, gin.H{"accountId": in.Account, "accountRun": run})
	})
	identityResult(c, err)
}
