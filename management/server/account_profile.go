package main

import (
	"context"
	"regexp"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type counterBinding struct {
	Counter  string `json:"counter"`
	External string `json:"external"`
}
type accountBindings struct {
	Traders  []string         `json:"traders"`
	Funds    []string         `json:"funds"`
	Counters []counterBinding `json:"counters"`
}
type accountTerminal struct {
	ID        string    `json:"id"`
	Name      string    `json:"name"`
	Enabled   bool      `json:"enabled"`
	Online    bool      `json:"online"`
	LastLogin time.Time `json:"lastLogin"`
}
type accountEvent struct {
	At       time.Time `json:"at"`
	Terminal string    `json:"terminal"`
	Action   string    `json:"action"`
}
type accountProfile struct {
	Account        account           `json:"account"`
	Bindings       accountBindings   `json:"bindings"`
	BindingsLocked bool              `json:"bindingsLocked"`
	Terminals      []accountTerminal `json:"terminals"`
	Events         []accountEvent    `json:"events"`
}

func loadBindings(ctx context.Context, tx pgx.Tx, user principal, row account) (accountBindings, bool, error) {
	var b accountBindings
	err := tx.QueryRow(ctx, `SELECT
        ARRAY(SELECT trader FROM manager_account_traders WHERE account_id=$1 ORDER BY trader),
        ARRAY(SELECT fund_id FROM manager_account_funds WHERE account_id=$1 ORDER BY fund_id),
        coalesce((SELECT jsonb_agg(jsonb_build_object('counter',counter,'external',external) ORDER BY counter,external)
            FROM manager_account_counters WHERE account_id=$1),'[]'::jsonb)`, row.ID).Scan(&b.Traders, &b.Funds, &b.Counters)
	if err != nil {
		return b, false, err
	}
	// Existing links must all be in the same group. An explicit account-only
	// grant reveals neither the linked IDs nor the ability to replace them.
	visible := []string{}
	for _, id := range b.Funds {
		if user.includesAccount(id, row.Group) {
			visible = append(visible, id)
		}
	}
	locked := len(visible) != len(b.Funds)
	b.Funds = visible
	return b, locked, nil
}

const terminalFields = `id,name,enabled,online,last_login`

func (a accounts) profile(c *gin.Context) {
	user := actor(c)
	ctx := c.Request.Context()
	var out accountProfile
	err := pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{AccessMode: pgx.ReadOnly, IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		current, err := accountByID(ctx, tx, user, c.Param("id"), false)
		if err != nil {
			return err
		}
		current.restrict(user)
		out.Account = current
		out.Bindings, out.BindingsLocked, err = loadBindings(ctx, tx, user, current)
		if err != nil {
			return err
		}
		rows, err := tx.Query(ctx, "SELECT "+terminalFields+" FROM manager_account_terminals WHERE account_id=$1 ORDER BY id", current.ID)
		if err != nil {
			return err
		}
		out.Terminals, err = pgx.CollectRows(rows, pgx.RowToStructByPos[accountTerminal])
		if err != nil {
			return err
		}
		rows, err = tx.Query(ctx, "SELECT at,terminal,action FROM manager_account_events WHERE account_id=$1 ORDER BY at DESC,id DESC LIMIT 50", current.ID)
		if err != nil {
			return err
		}
		out.Events, err = pgx.CollectRows(rows, pgx.RowToStructByPos[accountEvent])
		return err
	})
	accountResult(c, err, out)
}

var bindingCode = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9_.-]{0,31}$`)
var externalAccountCode = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9_.-]{0,47}$`)

func (b accountBindings) valid() bool {
	if b.Traders == nil || b.Funds == nil || b.Counters == nil || len(b.Traders) > 50 || len(b.Funds) > 50 || len(b.Counters) > 50 ||
		!uniqueValid(b.Traders, bindingCode.MatchString) || !uniqueValid(b.Funds, idPattern.MatchString) {
		return false
	}
	seen := map[counterBinding]bool{}
	for _, link := range b.Counters {
		if !bindingCode.MatchString(link.Counter) || !externalAccountCode.MatchString(link.External) || seen[link] {
			return false
		}
		seen[link] = true
	}
	return true
}

type profileEdit struct {
	Version int64  `json:"version"`
	Reason  string `json:"reason"`
}

func (a accounts) editProfile(c *gin.Context, req profileEdit, action string, apply func(pgx.Tx, account) (any, any, error)) {
	id := c.Param("id")
	req.Reason = strings.TrimSpace(req.Reason)
	if !idPattern.MatchString(id) || req.Version < 1 || !validText(req.Reason, 200) {
		fail(c, 400, "请核对目标账户、版本和原因")
		return
	}
	ctx := c.Request.Context()
	user := actor(c)
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		current, err := editableAccount(ctx, tx, user, id, req.Version)
		if err != nil {
			return err
		}
		before, after, err := apply(tx, current)
		if err != nil {
			return err
		}
		if _, err := tx.Exec(ctx, "UPDATE manager_accounts SET version=version+1 WHERE id=$1", id); err != nil {
			return err
		}
		return audit(ctx, tx, user.Username, action, id, req.Reason, before, after)
	})
	accountResult(c, err, gin.H{"ok": true})
}

func (a accounts) saveBindings(c *gin.Context) {
	var req struct {
		profileEdit
		accountBindings
	}
	if !readBody(c, &req) {
		return
	}
	if !req.accountBindings.valid() {
		fail(c, 400, "请核对绑定列表，三类编号各限 50 项且不可重复")
		return
	}
	user := actor(c)
	ctx := c.Request.Context()
	a.editProfile(c, req.profileEdit, "修改账户绑定", func(tx pgx.Tx, current account) (any, any, error) {
		old, locked, err := loadBindings(ctx, tx, user, current)
		if err != nil {
			return nil, nil, err
		}
		if locked {
			return nil, nil, errScope
		}
		if len(req.Counters) > 0 {
			var routed bool
			if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_account_routes WHERE master=$1)`, current.ID).Scan(&routed); err != nil {
				return nil, nil, err
			}
			if current.Parent != "" {
				if _, err := tx.Exec(ctx, "SELECT id FROM manager_accounts WHERE id=$1 FOR SHARE", current.Parent); err != nil {
					return nil, nil, err
				}
				if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_account_routes WHERE master=$1)`, current.Parent).Scan(&routed); err != nil {
					return nil, nil, err
				}
			}
			if routed {
				return nil, nil, accountError("请在账户关联中统一管理柜台路由")
			}
		}
		for _, id := range req.Funds {
			if id == current.ID {
				return nil, nil, accountError("不能绑定账户自身")
			}
			if !user.includesAccount(id, current.Group) {
				return nil, nil, errScope
			}
		}
		// Protect the selected funds against migration or closure until the
		// replacement relationship set and its audit entry commit together.
		var count int
		err = tx.QueryRow(ctx, `SELECT count(*) FROM (SELECT id FROM manager_accounts
            WHERE id=ANY($1::text[]) AND group_name=$2 AND purpose='资金账户' AND status<>'已销户'
            ORDER BY id FOR SHARE) AS selected`, req.Funds, current.Group).Scan(&count)
		if err != nil {
			return nil, nil, err
		}
		if count != len(req.Funds) {
			return nil, nil, accountError("请选择同组且尚未销户的资金账户")
		}
		for _, table := range []string{"manager_account_traders", "manager_account_funds", "manager_account_counters"} {
			if _, err := tx.Exec(ctx, "DELETE FROM "+table+" WHERE account_id=$1", current.ID); err != nil {
				return nil, nil, err
			}
		}
		if _, err := tx.Exec(ctx, "INSERT INTO manager_account_traders SELECT $1,unnest($2::text[])", current.ID, req.Traders); err != nil {
			return nil, nil, err
		}
		if _, err := tx.Exec(ctx, "INSERT INTO manager_account_funds SELECT $1,unnest($2::text[])", current.ID, req.Funds); err != nil {
			return nil, nil, err
		}
		if _, err := tx.Exec(ctx, `INSERT INTO manager_account_counters SELECT $1,counter,external
            FROM jsonb_to_recordset($2::jsonb) AS c(counter text,external text)`, current.ID, req.Counters); err != nil {
			return nil, nil, err
		}
		return old, req.accountBindings, nil
	})
}

func (a accounts) changeTerminal(c *gin.Context) {
	var req struct {
		profileEdit
		Terminal string `json:"terminal"`
		Action   string `json:"action"`
	}
	if !readBody(c, &req) {
		return
	}
	action := map[string]string{"revoke": "模拟终端强制下线", "disable": "禁用模拟终端", "enable": "启用模拟终端"}[req.Action]
	if action == "" || !bindingCode.MatchString(req.Terminal) {
		fail(c, 400, "请核对模拟终端及操作类型")
		return
	}
	ctx := c.Request.Context()
	a.editProfile(c, req.profileEdit, action, func(tx pgx.Tx, current account) (any, any, error) {
		var old accountTerminal
		err := tx.QueryRow(ctx, "SELECT "+terminalFields+" FROM manager_account_terminals WHERE account_id=$1 AND id=$2 FOR UPDATE",
			current.ID, req.Terminal).Scan(&old.ID, &old.Name, &old.Enabled, &old.Online, &old.LastLogin)
		if err != nil {
			return nil, nil, err
		}
		if req.Action == "revoke" && !old.Online || req.Action == "disable" && !old.Enabled || req.Action == "enable" && old.Enabled {
			return nil, nil, accountError("该操作不适用于当前模拟终端状态")
		}
		next := old
		next.Enabled = req.Action != "disable"
		next.Online = false
		if _, err := tx.Exec(ctx, "UPDATE manager_account_terminals SET enabled=$3,online=false WHERE account_id=$1 AND id=$2",
			current.ID, next.ID, next.Enabled); err != nil {
			return nil, nil, err
		}
		if _, err := tx.Exec(ctx, "INSERT INTO manager_account_events(account_id,terminal,action) VALUES($1,$2,$3)",
			current.ID, next.ID, action); err != nil {
			return nil, nil, err
		}
		return old, next, nil
	})
}
