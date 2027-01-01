package main

import (
	"context"
	"crypto/ed25519"
	"encoding/base64"
	"net"
	"slices"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type devicePolicy struct {
	Window     traderWindow `json:"window"`
	Version    int64        `json:"version"`
	Restricted bool         `json:"restricted"`
	Addresses  []string     `json:"addresses"`
	Keys       []string     `json:"keys"`
	Applicant  string       `json:"applicant"`
	Reason     string       `json:"reason"`
}
type deviceView struct {
	Trader  string        `json:"trader"`
	Current devicePolicy  `json:"current"`
	Pending *devicePolicy `json:"pending"`
}

func canonicalMAC(s string) string {
	mac, err := net.ParseMAC(strings.TrimSpace(s))
	if err != nil || len(mac) != 6 || mac[0]&1 != 0 || mac.String() == "00:00:00:00:00:00" {
		return ""
	}
	return strings.ToUpper(mac.String())
}
func deviceKey(s string) ed25519.PublicKey {
	key, err := base64.StdEncoding.DecodeString(s)
	if err != nil || len(key) != ed25519.PublicKeySize || base64.StdEncoding.EncodeToString(key) != s {
		return nil
	}
	return key
}
func normalizeDevices(addresses, keys []string) bool {
	if len(addresses) > 32 || len(keys) > 32 {
		return false
	}
	for i, v := range addresses {
		addresses[i] = canonicalMAC(v)
		if addresses[i] == "" || slices.Contains(addresses[:i], addresses[i]) {
			return false
		}
	}
	for i, v := range keys {
		if deviceKey(v) == nil || slices.Contains(keys[:i], v) {
			return false
		}
	}
	return true
}

func readDevicePolicy(ctx context.Context, tx pgx.Tx, trader string) (deviceView, error) {
	view := deviceView{Trader: trader, Current: devicePolicy{Restricted: true, Addresses: []string{}, Keys: []string{}}}
	var linked bool
	if err := tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_account_traders WHERE trader=$1)", trader).Scan(&linked); err != nil {
		return view, err
	}
	if !linked {
		return view, pgx.ErrNoRows
	}
	rows, err := tx.Query(ctx, `SELECT DISTINCT ON(state) state,id,restrict_mac,addresses,public_keys,applicant,reason,preferred_account,valid_from,valid_until
 FROM manager_trader_login_policy WHERE trader=$1 AND state IN ('pending','approved') ORDER BY state,id DESC`, trader)
	if err != nil {
		return view, err
	}
	defer rows.Close()
	for rows.Next() {
		var state string
		var p devicePolicy
		if err := rows.Scan(&state, &p.Version, &p.Restricted, &p.Addresses, &p.Keys, &p.Applicant, &p.Reason, &p.Window.Preferred, &p.Window.From, &p.Window.Until); err != nil {
			return view, err
		}
		if state == "approved" {
			view.Current = p
		} else {
			view.Pending = &p
		}
	}
	return view, rows.Err()
}

func (a accounts) devices(c *gin.Context) {
	if actor(c).Role != "admin" && !actor(c).Can("review") {
		fail(c, 403, "需要管理员或复核权限")
		return
	}
	trader := c.Query("trader")
	if !bindingCode.MatchString(trader) {
		fail(c, 400, "请填写交易员编号")
		return
	}
	ctx := c.Request.Context()
	var v deviceView
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		var e error
		v, e = readDevicePolicy(ctx, tx, trader)
		return e
	})
	if err != nil {
		mandateFailure(c, err)
		return
	}
	c.JSON(200, v)
}

func (a accounts) changeDevices(c *gin.Context) {
	var q struct {
		Window     *traderWindow `json:"window"`
		Trader     string        `json:"trader"`
		Version    int64         `json:"version"`
		Reason     string        `json:"reason"`
		Restricted *bool         `json:"restricted"`
		Addresses  []string      `json:"addresses"`
		Keys       []string      `json:"keys"`
		Decision   string        `json:"decision"`
	}
	if !readBody(c, &q) {
		return
	}
	q.Reason = strings.TrimSpace(q.Reason)
	review := q.Decision != ""
	if review {
		if !actor(c).Can("review") {
			fail(c, 403, "没有复核权限")
			return
		}
	} else if actor(c).Role != "admin" {
		fail(c, 403, "需要管理员权限")
		return
	}
	if !bindingCode.MatchString(q.Trader) || !validText(q.Reason, 200) || q.Version < 0 ||
		review && (q.Decision != "approved" && q.Decision != "rejected" || q.Window != nil || q.Restricted != nil || q.Addresses != nil || q.Keys != nil) ||
		!review && (q.Window == nil || q.Restricted == nil || q.Addresses == nil || q.Keys == nil || !normalizeDevices(q.Addresses, q.Keys)) {
		fail(c, 400, "请核对限制开关、MAC 地址、客户端公钥及原因，每类最多 32 个且不可重复")
		return
	}
	who := actor(c).Username
	var after deviceView
	err := (&sessions{db: a.db}).editIdentity(c, func(ctx context.Context, tx pgx.Tx) error {
		if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(197716,hashtext($1))", q.Trader); err != nil {
			return err
		}
		before, err := readDevicePolicy(ctx, tx, q.Trader)
		if err != nil {
			return err
		}
		action := "申请交易员登录限制"
		if review {
			p := before.Pending
			if p == nil || p.Version != q.Version {
				return errMandateChanged
			}
			if p.Applicant == who {
				return errScope
			}
			action = "驳回交易员登录限制"
			if q.Decision == "approved" {
				if err := p.Window.validate(ctx, tx, q.Trader); err != nil {
					return err
				}
				action = "批准交易员登录限制"
			}
			_, err = tx.Exec(ctx, "UPDATE manager_trader_login_policy SET state=$1,reviewer=$2,note=$3,reviewed_at=now() WHERE id=$4 AND state='pending'", q.Decision, who, q.Reason, q.Version)
		} else {
			if before.Pending != nil || q.Version != before.Current.Version {
				return errMandateChanged
			}
			if err := q.Window.validate(ctx, tx, q.Trader); err != nil {
				return err
			}
			_, err = tx.Exec(ctx, "INSERT INTO manager_trader_login_policy(trader,restrict_mac,addresses,public_keys,applicant,reason,preferred_account,valid_from,valid_until) VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)", q.Trader, *q.Restricted, q.Addresses, q.Keys, who, q.Reason, q.Window.Preferred, q.Window.From, q.Window.Until)
		}
		if err != nil {
			return err
		}
		after, err = readDevicePolicy(ctx, tx, q.Trader)
		if err != nil {
			return err
		}
		return audit(ctx, tx, who, action, q.Trader, q.Reason, before, after)
	})
	if err != nil {
		mandateFailure(c, err)
		return
	}
	c.JSON(200, after)
}
