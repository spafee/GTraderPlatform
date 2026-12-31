package main

import (
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"net/url"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

//go:embed topology.sql
var topologySchema string

func registerTopology(r *gin.RouterGroup, a accounts) {
	admin := r.Group("", requireAdmin, entireScope, require("accounts.read"))
	admin.GET("/account-links", a.links)
	admin.GET("/account-links/family", a.family)
	admin.GET("/account-links/resolve", a.resolve)
	admin.POST("/counter-accounts", require("accounts.write"), a.counterAccount)
	admin.PUT("/account-links/routes", require("accounts.write"), a.routes)
	admin.PUT("/account-links/source", require("accounts.write"), a.linkSource)
	admin.GET("/counter-accounts/statement", require("funds.read"), a.counterTemplate)
	admin.POST("/counter-accounts/statement", require("funds.write"), a.statement)
}

type externalAccount struct {
	Code       string `json:"code"`
	Vendor     string `json:"vendor"`
	Broker     string `json:"broker"`
	Login      string `json:"login"`
	External   string `json:"external"`
	Name       string `json:"name"`
	Trade      string `json:"trade"`
	Quote      string `json:"quote"`
	Credential string `json:"credential"`
	Enabled    bool   `json:"enabled"`
	Version    int64  `json:"version"`
}

func validFront(s string) bool {
	u, err := url.Parse(s)
	if err != nil || len(s) > 200 || u.User != nil || u.Hostname() == "" || (u.Scheme != "tcp" && u.Scheme != "ssl") || s != u.Scheme+"://"+u.Host {
		return false
	}
	port, err := strconv.ParseUint(u.Port(), 10, 16)
	return err == nil && port > 0
}
func (a accounts) counterAccount(c *gin.Context) {
	var in struct {
		externalAccount
		EnabledFlag *bool `json:"enabled"`
		Reason      string
	}
	if !readBody(c, &in) {
		return
	}
	if in.EnabledFlag == nil {
		fail(c, 400, "请明确启用状态")
		return
	}
	in.Enabled = *in.EnabledFlag
	if (in.Vendor != "CTP" && in.Vendor != "TAP") || !bindingCode.MatchString(in.Code) || !bindingCode.MatchString(in.Broker) ||
		!externalAccountCode.MatchString(in.Login) || !externalAccountCode.MatchString(in.External) || !validGroup(in.Name) ||
		!validFront(in.Trade) || !validFront(in.Quote) || !bindingCode.MatchString(in.Credential) || in.Version < 0 || !validText(strings.TrimSpace(in.Reason), 200) {
		fail(c, 400, "请核对柜台、账户及凭据引用，前置地址须为 tcp://主机:端口 或 ssl://主机:端口")
		return
	}
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		var before *externalAccount
		if in.Version > 0 {
			var old externalAccount
			if err := tx.QueryRow(ctx, "SELECT to_jsonb(x) FROM manager_counter_accounts x WHERE code=$1 FOR UPDATE", in.Code).Scan(&old); err != nil {
				return err
			}
			if old.Version != in.Version {
				return errVersion
			}
			if old.Vendor != in.Vendor || old.External != in.External || old.Broker != in.Broker {
				return accountError("柜台身份不可覆盖，请另建账户")
			}
			var bound bool
			if err := tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_account_routes WHERE counter=$1)", in.Code).Scan(&bound); err != nil {
				return err
			}
			if bound && !in.Enabled {
				return accountError("请先解除所有市场路由再停用柜台账户")
			}
			before = &old
		}
		stmt := `INSERT INTO manager_counter_accounts(code,vendor,broker,external,name,login,trade,quote,credential,enabled)
 VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10) RETURNING version`
		if before != nil {
			stmt = `UPDATE manager_counter_accounts SET name=$5,login=$6,trade=$7,quote=$8,credential=$9,enabled=$10,version=version+1
 WHERE code=$1 AND vendor=$2 AND broker=$3 AND external=$4 RETURNING version`
		}
		if err := tx.QueryRow(ctx, stmt, in.Code, in.Vendor, in.Broker, in.External, in.Name, in.Login, in.Trade, in.Quote, in.Credential, in.Enabled).Scan(&in.Version); err != nil {
			return err
		}
		return audit(ctx, tx, actor(c).Username, "维护柜台账户", in.Code, in.Reason, before, in.externalAccount)
	})
	accountResult(c, err, in.externalAccount)
}

type marketRoute struct {
	Market  string `json:"market"`
	Counter string `json:"counter"`
	Version int64  `json:"version"`
}

const routeSQL = `SELECT coalesce(jsonb_agg(jsonb_build_object('market',r.market,'counter',r.counter,'version',c.version) ORDER BY r.market),'[]')
 FROM manager_account_routes r JOIN manager_counter_accounts c ON c.code=r.counter WHERE r.master=`

func (a accounts) routes(c *gin.Context) {
	var in struct {
		Account string
		profileEdit
		Direct *bool
		Routes []marketRoute
	}
	if !readBody(c, &in) {
		return
	}
	if in.Direct == nil || in.Routes == nil || len(in.Routes) > 100 || !validText(strings.TrimSpace(in.Reason), 200) {
		fail(c, 400, "请核对是否直交、市场路由及原因")
		return
	}
	ctx := c.Request.Context()
	user := actor(c)
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		owner, err := editableAccount(ctx, tx, user, in.Account, in.Version)
		if err != nil {
			return err
		}
		if owner.Level != "主账户" {
			return accountError("只有主账户可以配置路由，子账户继承所属主账户")
		}
		var legacy bool
		if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_account_counters c JOIN manager_accounts a ON a.id=c.account_id WHERE coalesce(a.parent_id,a.id)=$1)`, owner.ID).Scan(&legacy); err != nil {
			return err
		}
		if legacy && len(in.Routes) > 0 {
			return accountError("请先核对并解除本组原有的单户柜台映射")
		}
		var prev []marketRoute
		var direct *bool
		if err = tx.QueryRow(ctx, `SELECT (`+routeSQL+`$1),(SELECT direct FROM manager_family_policy WHERE master=$1)`, owner.ID).Scan(&prev, &direct); err != nil {
			return err
		}
		seen := map[string]bool{}
		for _, r := range in.Routes {
			if seen[r.Market] || !opsCode.MatchString(r.Market) || !bindingCode.MatchString(r.Counter) {
				return accountError("每个市场只能指定一个柜台账户")
			}
			seen[r.Market] = true
			var version int64
			err = tx.QueryRow(ctx, "SELECT version FROM manager_counter_accounts WHERE code=$1 AND enabled FOR SHARE", r.Counter).Scan(&version)
			if errors.Is(err, pgx.ErrNoRows) {
				return accountError("柜台账户不存在或已停用")
			}
			if err != nil {
				return err
			}
			if version != r.Version {
				return errVersion
			}
		}
		if _, err = tx.Exec(ctx, `INSERT INTO manager_family_policy VALUES($1,$2) ON CONFLICT(master) DO UPDATE SET direct=excluded.direct`, owner.ID, *in.Direct); err != nil {
			return err
		}
		if _, err = tx.Exec(ctx, "DELETE FROM manager_account_routes WHERE master=$1", owner.ID); err != nil {
			return err
		}
		for _, r := range in.Routes {
			if _, err = tx.Exec(ctx, "INSERT INTO manager_account_routes VALUES($1,$2,$3)", owner.ID, r.Market, r.Counter); err != nil {
				return err
			}
		}
		if _, err = tx.Exec(ctx, "UPDATE manager_accounts SET version=version+1 WHERE id=$1 OR parent_id=$1", owner.ID); err != nil {
			return err
		}
		return audit(ctx, tx, user.Username, "配置主账户路由", owner.ID, in.Reason, gin.H{"direct": direct, "routes": prev}, gin.H{"direct": *in.Direct, "routes": in.Routes})
	})
	accountResult(c, err, gin.H{"ok": true})
}

type resolution struct {
	Master    string `json:"master"`
	Counter   string `json:"counter"`
	Denial    string `json:"denial"`
	Managed   bool   `json:"managed"`
	CloseOnly bool   `json:"closeOnly"`
}

// Resolve only inside the offline control plane. This is not an order grant.
func resolveMarket(ctx context.Context, tx pgx.Tx, id, market string) (resolution, error) {
	var out resolution
	var direct bool
	var state, parentState string
	err := tx.QueryRow(ctx, `SELECT p.id,a.status,p.status,f.master IS NOT NULL,coalesce(f.direct,false),coalesce(c.code,'')
 FROM manager_accounts a JOIN manager_accounts p ON p.id=coalesce(a.parent_id,a.id)
 LEFT JOIN manager_family_policy f ON f.master=p.id
 LEFT JOIN manager_account_routes r ON r.master=f.master AND r.market=$2
 LEFT JOIN manager_counter_accounts c ON c.code=r.counter AND c.enabled WHERE a.id=$1`, id, market).Scan(&out.Master, &state, &parentState, &out.Managed, &direct, &out.Counter)
	if err != nil {
		return out, err
	}
	out.CloseOnly = state == "只平仓" || parentState == "只平仓"
	switch {
	case !out.Managed:
		out.Denial = "主账户未配置路由"
	case state != "正常" && state != "只平仓" || parentState != "正常" && parentState != "只平仓":
		out.Denial = "主账户或本户状态受限"
	case out.Master == id && !direct:
		out.Denial = "主账户已关闭直接交易"
	case out.Counter == "":
		out.Denial = "该市场未指定可用柜台"
	}
	if out.Denial != "" {
		out.Counter = ""
	}
	return out, nil
}

func (a accounts) resolve(c *gin.Context) {
	var out resolution
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		var err error
		out, err = resolveMarket(ctx, tx, c.Query("account"), c.Query("market"))
		return err
	})
	accountResult(c, err, out)
}

func (a accounts) linkSource(c *gin.Context) {
	var in struct {
		profileEdit
		Account, Run, Original, Previous string
	}
	if !readBody(c, &in) {
		return
	}
	run, _, active := runtimeSource()
	if !active || !nativeReader(c) || in.Run != run || !validText(strings.TrimSpace(in.Reason), 200) || in.Original == in.Previous {
		fail(c, 400, "请核对当前批次、原始交易编号与原因")
		return
	}
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		row, err := editableAccount(ctx, tx, actor(c), in.Account, in.Version)
		if err != nil {
			return err
		}
		if row.Level != "主账户" && row.Level != "子账户" {
			return accountError("请先明确主子关系")
		}
		var old string
		if err = tx.QueryRow(ctx, `SELECT coalesce((SELECT original FROM manager_trade_links WHERE run=$1 AND account_id=$2),'')`, run, in.Account).Scan(&old); err != nil {
			return err
		}
		if old != in.Previous {
			return errVersion
		}
		if _, err = tx.Exec(ctx, "DELETE FROM manager_trade_links WHERE run=$1 AND account_id=$2", run, in.Account); err != nil {
			return err
		}
		if in.Original != "" {
			tag, err := tx.Exec(ctx, `INSERT INTO manager_trade_links(run,original,account_id)
    SELECT $1,$2,$3 WHERE EXISTS(SELECT FROM manager_v2_proofs WHERE run=$1 AND account=$2 AND kind='funds' AND line>0)
    AND EXISTS(SELECT FROM manager_v2_checks WHERE run=$1 AND captured_at=$4 AND NOT frozen AND confirmed=segments)`, run, in.Original, in.Account, runtimeCut)
			if err != nil {
				return err
			}
			if tag.RowsAffected() != 1 {
				return accountError("缺少本批次已核账的交易编号")
			}
		}
		if _, err = tx.Exec(ctx, "UPDATE manager_accounts SET version=version+1 WHERE id=$1", row.ID); err != nil {
			return err
		}
		return audit(ctx, tx, actor(c).Username, "关联交易编号", row.ID, in.Reason, gin.H{"run": run, "original": old}, gin.H{"run": run, "original": in.Original})
	})
	accountResult(c, err, gin.H{"ok": true})
}

func (a accounts) links(c *gin.Context) {
	run, _, _ := runtimeSource()
	if !nativeReader(c) {
		run = ""
	}
	var out json.RawMessage
	err := a.db.QueryRow(c.Request.Context(), `SELECT jsonb_build_object(
 'counters',coalesce((SELECT jsonb_agg(to_jsonb(c) ORDER BY code) FROM manager_counter_accounts c),'[]'),
 'accounts',coalesce((SELECT jsonb_agg(jsonb_build_object('id',a.id,'name',a.name,'group',a.group_name,'status',a.status,
 'version',a.version,'level',a.level,'parent',coalesce(a.parent_id,''),'direct',coalesce(p.direct,false),
 'original',coalesce(t.original,''),'routes',(`+routeSQL+`a.id)) ORDER BY a.id)
 FROM manager_accounts a LEFT JOIN manager_family_policy p ON p.master=a.id
 LEFT JOIN manager_trade_links t ON t.run=$1 AND t.account_id=a.id WHERE a.status<>'已销户'),'[]'),
 'markets',ARRAY(SELECT code FROM manager_ops_exchange ORDER BY code),
 'run',$1::text,'originals',ARRAY(SELECT DISTINCT account FROM manager_v2_proofs
 WHERE run=$1 AND kind='funds' AND line>0 AND EXISTS(SELECT FROM manager_v2_checks WHERE run=$1 AND captured_at=$2 AND NOT frozen AND confirmed=segments) ORDER BY account)
 )`, run, runtimeCut).Scan(&out)
	accountResult(c, err, out)
}

func (a accounts) family(c *gin.Context) {
	var out json.RawMessage
	err := a.db.QueryRow(c.Request.Context(), familySQL, c.Query("account"), tradeDay).Scan(&out)
	accountResult(c, err, out)
}
