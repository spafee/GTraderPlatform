package main

import (
	"context"
	"crypto/rand"
	"errors"
	"slices"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/traderlogin"
)

var errDeskConflict = errors.New("unresolved simulation binding")
var errTraderLogin = errors.New("trader login refused")

// A desk has no verified cross-day carry yet. The absence of today's
// handoff cannot release the prior desk's reservations. Only first binding
// needs serialization across traders, including processes with different dates.
func bindTraderDay(ctx context.Context, tx pgx.Tx, day, epoch string) error {
	var occupied bool
	if err := tx.QueryRow(ctx, "SELECT EXISTS (SELECT FROM manager_trader_desks)").Scan(&occupied); err != nil {
		return err
	}
	if !occupied {
		// Under READ COMMITTED the statement after the lock sees a winning
		// login's commit, or can claim the empty desk if that login rolled back.
		if _, err := tx.Exec(ctx, "LOCK TABLE manager_trader_desks IN SHARE ROW EXCLUSIVE MODE"); err != nil {
			return err
		}
		if _, err := tx.Exec(ctx, `INSERT INTO manager_trader_desks(day,epoch)
    SELECT $1::date,$2 WHERE NOT EXISTS (SELECT FROM manager_trader_desks)`, day, epoch); err != nil {
			return err
		}
	}
	return verifyTraderBinding(ctx, tx, day, epoch)
}

func verifyTraderBinding(ctx context.Context, tx pgx.Tx, day, epoch string) error {
	var conflict bool
	if err := tx.QueryRow(ctx, deskConflictSQL, day, epoch).Scan(&conflict); err != nil {
		return err
	}
	if conflict {
		return errDeskConflict
	}
	return nil
}

const deskConflictSQL = `SELECT EXISTS(SELECT FROM manager_trader_desks WHERE day<>$1::date OR epoch<>$2)`

func (a *traderDesk) traderLogin(c *gin.Context) {
	var q traderlogin.Proof
	if !readBody(c, &q) {
		return
	}
	const denied = "交易员身份、授权或登录设备不符合要求"
	if !bindingCode.MatchString(q.Trader) || len(q.MAC) > 32 || !q.Valid(deviceKey(q.PublicKey), time.Now()) {
		fail(c, 401, denied)
		return
	}
	ctx := c.Request.Context()
	token := rand.Text()
	var ids []string
	var revisions []byte
	var expires time.Time
	var preferred string
	err := pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{IsoLevel: pgx.ReadCommitted}, func(tx pgx.Tx) error {
		if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(197716,hashtext($1))", q.Trader); err != nil {
			return err
		}
		v, err := readDevicePolicy(ctx, tx, q.Trader)
		if err != nil {
			return err
		}
		p := v.Current
		mac := canonicalMAC(q.MAC)
		if p.Version == 0 || !slices.Contains(p.Keys, q.PublicKey) || p.Restricted && (mac == "" || !slices.Contains(p.Addresses, mac)) {
			return errTraderLogin
		}
		err = tx.QueryRow(ctx, `SELECT coalesce(array_agg(t.account_id ORDER BY t.account_id),ARRAY[]::text[]), coalesce(jsonb_object_agg(t.account_id,a.version),'{}'::jsonb) FROM manager_account_traders t JOIN manager_accounts a ON a.id=t.account_id WHERE t.trader=$1 AND a.purpose='交易账户' AND a.status IN ('正常','只平仓') AND a.parent_id IS NOT NULL`, q.Trader).Scan(&ids, &revisions)
		if err != nil {
			return err
		}
		if slices.Contains(ids, p.Window.Preferred) {
			preferred = p.Window.Preferred
		}
		if len(ids) == 0 {
			return errTraderLogin
		}
		// This cold binding is part of login, never the C++ admission path.
		if err = bindTraderDay(ctx, tx, tradeDay, a.epoch); err != nil {
			return err
		}
		// Keep nonce tombstones for longer than the signature lifetime even if
		// a device is revoked. A new approval never restores an older session.
		if _, err = tx.Exec(ctx, "DELETE FROM manager_trader_sessions WHERE expires_at < now()-interval '5 minutes'"); err != nil {
			return err
		}
		err = tx.QueryRow(ctx, `INSERT INTO manager_trader_sessions(digest,policy,nonce,accounts,epoch,expires_at)
 SELECT $1,$2,$3,$4,$6,least(clock_timestamp()+interval '8 hours',valid_until)
 FROM manager_trader_login_policy WHERE id=$2 AND abs(extract(epoch FROM clock_timestamp())-$5::bigint)<=60
 AND (valid_from IS NULL OR valid_from<=clock_timestamp())
 AND (valid_until IS NULL OR valid_until>clock_timestamp())
 ON CONFLICT DO NOTHING RETURNING expires_at`, sessionDigest(token), p.Version, q.Nonce, revisions, q.Issued, a.epoch).Scan(&expires)
		if err != nil {
			return err
		}
		return audit(ctx, tx, "交易员/"+q.Trader, "交易员登录", q.Trader, "离线客户端", nil, gin.H{"version": p.Version, "restricted": p.Restricted, "accounts": len(ids)})
	})
	if errors.Is(err, errDeskConflict) {
		fail(c, 409, "模拟账簿已绑定其他交易日或实例，请核对原账簿，禁止重复上场")
		return
	}
	if errors.Is(err, pgx.ErrNoRows) || errors.Is(err, errTraderLogin) {
		fail(c, 401, denied)
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{"book": a.epoch, "token": token, "expires": expires, "accounts": ids, "preferred": preferred, "day": tradeDay})
}

// Revalidate membership and the approved device policy in the same read
// snapshot used by the isolated order compiler. No SQL enters the C++ owner.
func (a *traderDesk) traderScope(ctx context.Context, tx pgx.Tx, auth string) (principal, error) {
	token, ok := strings.CutPrefix(auth, "Bearer ")
	if !ok || len(token) < 22 || len(token) > 128 {
		return principal{}, errTraderLogin
	}
	var p principal
	err := tx.QueryRow(ctx, `SELECT d.trader, ARRAY(SELECT t.account_id FROM manager_account_traders t JOIN `+tradingAccountsSQL+` a ON a.id=t.account_id
 WHERE t.trader=d.trader AND (s.accounts->>t.account_id)::bigint BETWEEN a.grant_floor AND a.version AND a.purpose='交易账户' AND a.status IN ('正常','只平仓') AND a.parent_id IS NOT NULL)
 FROM manager_trader_sessions s JOIN manager_trader_login_policy d ON d.id=s.policy
 JOIN manager_trader_desks k ON k.epoch=s.epoch AND k.day=$3::date
 WHERE s.digest=$1 AND s.epoch=$2 AND s.expires_at>clock_timestamp() AND d.state='approved'
 AND (d.valid_from IS NULL OR d.valid_from<=clock_timestamp()) AND (d.valid_until IS NULL OR d.valid_until>clock_timestamp())
 AND NOT EXISTS(SELECT FROM manager_trader_login_policy n WHERE n.trader=d.trader AND n.state='approved' AND n.id>d.id)`, sessionDigest(token), a.epoch, tradeDay).Scan(&p.Username, &p.Accounts)
	if errors.Is(err, pgx.ErrNoRows) || err == nil && len(p.Accounts) == 0 {
		return principal{}, errTraderLogin
	}
	return p, err
}
