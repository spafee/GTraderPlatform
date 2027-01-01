package main

import (
	"context"
	"crypto/aes"
	"crypto/cipher"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base32"
	"encoding/base64"
	"encoding/binary"
	"errors"
	"os"
	"path/filepath"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/pquerna/otp"
	"github.com/pquerna/otp/totp"
	"golang.org/x/crypto/bcrypt"
)

var errFactor = errors.New("invalid or consumed factor")
var errFactorKey = errors.New("manager factor key unavailable")

type factorStore struct {
	box         cipher.AEAD
	fingerprint [32]byte
	now         func() time.Time
}

func loadFactorStore() (factorStore, error) {
	path := os.Getenv("MANAGER_MFA_KEY_FILE")
	if path == "" {
		return factorStore{}, nil
	}
	info, err := os.Lstat(path)
	if err != nil || !filepath.IsAbs(path) || !info.Mode().IsRegular() || info.Mode().Perm()&0077 != 0 || info.Size() != 32 {
		return factorStore{}, errFactorKey
	}
	key, err := os.ReadFile(path)
	if err != nil || len(key) != 32 {
		return factorStore{}, errFactorKey
	}
	defer clear(key)
	block, err := aes.NewCipher(key)
	if err != nil {
		return factorStore{}, errFactorKey
	}
	box, err := cipher.NewGCMWithRandomNonce(block)
	if err != nil {
		return factorStore{}, errFactorKey
	}
	return factorStore{box: box, fingerprint: sha256.Sum256(key), now: time.Now}, nil
}

// Enrollment tickets expire in five minutes and are bound to the
// authenticated browser, user and password version. No pending seed in SQL.
func enrollmentContext(c *gin.Context, v grantVersion) []byte {
	cookie, _ := c.Cookie(cookieName)
	return append([]byte("enroll/"+v.username+"/"+strconv.FormatInt(v.userVersion, 10)+"/"), sessionDigest(cookie)...)
}

func codeStep(secret []byte, code string, last int64, now time.Time) (int64, error) {
	if len(code) != 6 {
		return 0, errFactor
	}
	opts := totp.ValidateOpts{Period: 30, Digits: otp.DigitsSix, Algorithm: otp.AlgorithmSHA1}
	for _, step := range []int64{now.Unix() / 30, now.Unix()/30 - 1} {
		if step <= last {
			continue
		}
		ok, err := totp.ValidateCustom(code, string(secret), time.Unix(step*30, 0), opts)
		if err == nil && ok {
			return step, nil
		}
	}
	return 0, errFactor
}

// A consumed code and the new session commit together under sessionLock.
// Replicas without the wrapping key must never fall back to password only.
func (f factorStore) verify(ctx context.Context, tx pgx.Tx, name, code string, required bool) error {
	var sealed []byte
	var last int64
	err := tx.QueryRow(ctx, "SELECT sealed,last_step FROM manager_mfa WHERE username=$1 FOR UPDATE", name).Scan(&sealed, &last)
	if errors.Is(err, pgx.ErrNoRows) {
		if required {
			return errVersion
		}
		return nil
	}
	if err != nil {
		return err
	}
	if f.box == nil {
		return errFactorKey
	}
	secret, err := f.box.Open(nil, nil, sealed, []byte("active/"+name))
	if err != nil {
		return errFactorKey
	}
	defer clear(secret)
	step, err := codeStep(secret, code, last, f.now())
	if err != nil {
		return err
	}
	_, err = tx.Exec(ctx, "UPDATE manager_mfa SET last_step=$2 WHERE username=$1", name, step)
	return err
}

func (a *sessions) factorStatus(c *gin.Context) {
	var enabled bool
	if err := a.db.QueryRow(c.Request.Context(), "SELECT EXISTS(SELECT FROM manager_mfa WHERE username=$1)", actor(c).Username).Scan(&enabled); err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{"enabled": enabled, "available": a.factor.box != nil})
}

func (a *sessions) changeFactor(c *gin.Context) {
	var in struct {
		Action   string `json:"action"`
		Password string `json:"password"`
		Code     string `json:"code"`
		Ticket   string `json:"ticket"`
	}
	if !readBody(c, &in) {
		return
	}
	if in.Action != "begin" && in.Action != "confirm" && in.Action != "disable" {
		fail(c, 400, "请选择绑定、确认或停用")
		return
	}
	f := a.factor
	if f.box == nil {
		fail(c, 503, "此实例未配置动态口令密钥")
		return
	}
	name := actor(c).Username
	_, v, h, err := a.resolve(c.Request.Context(), a.db, name, true)
	if err != nil {
		identityResult(c, err)
		return
	}
	if in.Action != "confirm" && (len(in.Password) > 72 || bcrypt.CompareHashAndPassword(h, []byte(in.Password)) != nil) {
		if a.recordFailure(c, v) {
			fail(c, 400, "当前密码错误")
		}
		return
	}
	var enrollment gin.H
	err = a.editIdentity(c, func(ctx context.Context, tx pgx.Tx) error {
		var enabled bool
		if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_mfa WHERE username=$1)
 FROM manager_users WHERE username=$1 AND version=$2 AND (locked_until IS NULL OR locked_until<=clock_timestamp()) FOR UPDATE`, name, v.userVersion).Scan(&enabled); err != nil {
			return err
		}
		if enabled != (in.Action == "disable") {
			return errVersion
		}
		action := "启用动态口令"
		if in.Action == "disable" {
			if err := f.verify(ctx, tx, name, in.Code, true); err != nil {
				return err
			}
			if _, err := tx.Exec(ctx, "DELETE FROM manager_mfa WHERE username=$1", name); err != nil {
				return err
			}
			action = "停用动态口令"
		} else {
			// Pin one key across management instances, including after a restart.
			if _, err := tx.Exec(ctx, "INSERT INTO manager_mfa_key(fingerprint) VALUES($1) ON CONFLICT DO NOTHING", f.fingerprint[:]); err != nil {
				return err
			}
			var matches bool
			if err := tx.QueryRow(ctx, "SELECT fingerprint=$1 FROM manager_mfa_key WHERE singleton", f.fingerprint[:]).Scan(&matches); err != nil {
				return err
			}
			if !matches {
				return errFactorKey
			}
			aad := enrollmentContext(c, v)
			if in.Action == "begin" {
				seed := make([]byte, 20)
				if _, err := rand.Read(seed); err != nil {
					return err
				}
				secret := base32.StdEncoding.EncodeToString(seed)
				payload := binary.BigEndian.AppendUint64(nil, uint64(f.now().Unix()))
				ticket := f.box.Seal(nil, nil, append(payload, secret...), aad)
				enrollment = gin.H{"secret": secret, "ticket": base64.RawURLEncoding.EncodeToString(ticket)}
				return audit(ctx, tx, name, "申请绑定动态口令", name, "", nil, nil)
			}
			if len(in.Ticket) > 128 {
				return errFactor
			}
			ticket, err := base64.RawURLEncoding.DecodeString(in.Ticket)
			if err != nil {
				return errFactor
			}
			payload, err := f.box.Open(nil, nil, ticket, aad)
			if err != nil || len(payload) != 40 {
				return errFactor
			}
			defer clear(payload)
			now := f.now()
			age := now.Unix() - int64(binary.BigEndian.Uint64(payload))
			if age < 0 || age >= 300 {
				return errFactor
			}
			step, err := codeStep(payload[8:], in.Code, -1, now)
			if err != nil {
				return err
			}
			sealed := f.box.Seal(nil, nil, payload[8:], []byte("active/"+name))
			if _, err = tx.Exec(ctx, "INSERT INTO manager_mfa(username,sealed,last_step) VALUES($1,$2,$3)", name, sealed, step); err != nil {
				return err
			}
		}
		return updateIdentity(ctx, tx, name, name, v.userVersion, action, "", nil, false, nil)
	})
	if errors.Is(err, errFactorKey) {
		fail(c, 503, "动态口令服务不可用")
		return
	}
	if errors.Is(err, errFactor) {
		if a.recordFailure(c, v) {
			fail(c, 400, "动态口令无效、已使用或绑定已过期")
		}
		return
	}
	if err == nil && enrollment != nil {
		c.Header("Cache-Control", "no-store")
		c.JSON(200, enrollment)
		return
	}
	if err == nil {
		setSession(c, "", -1)
	}
	identityResult(c, err)
}
