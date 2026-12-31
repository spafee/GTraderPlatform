package main

import (
	"context"
	"errors"
	"regexp"
	"strings"
	"unicode"
	"unicode/utf8"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

type accounts struct{ db *pgxpool.Pool }

// All decimal values cross JSON boundaries as strings. Rates are percentages.
type summary struct {
	Equity       string  `json:"equity"`
	Margin       string  `json:"margin"`
	Available    string  `json:"available"`
	PnL          string  `json:"pnl"`
	Fee          string  `json:"fee"`
	Risk         *string `json:"risk"`
	Held         string  `json:"held"`
	FrozenMargin string  `json:"frozenMargin"`
	FrozenFee    string  `json:"frozenFee"`
}
type settings struct {
	ID         string `json:"id"`
	Name       string `json:"name"`
	Group      string `json:"group"`
	Status     string `json:"status"`
	Version    int64  `json:"version"`
	MarginRate string `json:"marginRate"`
	OpenRate   string `json:"openRate"`
	CloseRate  string `json:"closeRate"`
	TodayRate  string `json:"todayRate"`
}
type accountDetail struct {
	Purpose         string `json:"purpose"`
	Level           string `json:"level"`
	Type            string `json:"type"`
	Parent          string `json:"parent"`
	ParentHidden    bool   `json:"parentHidden"`
	Template        string `json:"template"`
	TemplateVersion int64  `json:"templateVersion"`
}
type accountConfig struct {
	settings
	accountDetail
}
type account struct {
	accountConfig
	summary
}

func (a *account) restrict(p principal) {
	if a.Parent != "" && !p.includesAccount(a.Parent, a.Group) {
		a.Parent = ""
		a.ParentHidden = true
	}
}

type accountInput struct {
	settings
	Reason  string  `json:"reason"`
	Purpose string  `json:"purpose,omitempty"`
	Level   string  `json:"level,omitempty"`
	Type    string  `json:"type,omitempty"`
	Parent  *string `json:"parent,omitempty"`
}

const accountFields = `id,name,group_name,status,version,
    margin_rate::text,open_rate::text,close_rate::text,today_rate::text,
    equity::text,margin::text,(equity-margin-held-frozen_margin-frozen_fee)::text,pnl::text,fee::text,
    round(margin*100/nullif(equity,0),2)::text,
    level,purpose,account_type,coalesce(parent_id,''),coalesce(template_name,''),coalesce(template_version,0),
    held::text,frozen_margin::text,frozen_fee::text`

func scanAccount(row pgx.Row) (account, error) {
	var a account
	err := row.Scan(&a.ID, &a.Name, &a.Group, &a.Status, &a.Version, &a.MarginRate, &a.OpenRate, &a.CloseRate, &a.TodayRate,
		&a.Equity, &a.Margin, &a.Available, &a.PnL, &a.Fee, &a.Risk, &a.Level, &a.Purpose, &a.Type, &a.Parent, &a.Template, &a.TemplateVersion, &a.Held, &a.FrozenMargin, &a.FrozenFee)
	return a, err
}

var (
	idPattern   = regexp.MustCompile(`^[0-9]{6,18}$`)
	ratePattern = regexp.MustCompile(`^((0|[1-9][0-9]?)(\.[0-9]{1,6})?|100(\.0{1,6})?)$`)
	errVersion  = errors.New("account version conflict")
)

func validGroup(s string) bool {
	return validText(s, 40) && s == strings.TrimSpace(s)
}
func openStatus(s string) bool {
	return s == "正常" || s == "只读" || s == "只平仓" || s == "禁止交易" || s == "已冻结"
}
func validStatus(s string) bool { return openStatus(s) || s == "已停用" || s == "已销户" }
func validAccountLevel(s string) bool {
	return s == "独立账户" || s == "主账户" || s == "子账户"
}
func validAccountPurpose(s string) bool {
	return s == "未设置" || s == "资金账户" || s == "交易账户"
}

// Older create requests expressed either relationship or purpose in level.
// Never infer a missing purpose from a family relationship.
func openingClassification(level, purpose string) (string, string) {
	if level == "" {
		level = "独立账户"
		if purpose == "" {
			purpose = "交易账户"
		}
	}
	if purpose == "" {
		if level == "交易账户" || level == "资金账户" {
			return "独立账户", level
		}
		purpose = "未设置"
	}
	return level, purpose
}
func validAccountType(s string) bool {
	return s == "自营" || s == "资管" || s == "模拟" || s == "测试"
}
func validText(s string, limit int) bool {
	return s != "" && utf8.RuneCountInString(s) <= limit && strings.IndexFunc(s, unicode.IsControl) < 0
}

func (in *accountInput) valid() bool {
	in.Name = strings.TrimSpace(in.Name)
	in.Reason = strings.TrimSpace(in.Reason)
	return idPattern.MatchString(in.ID) && validText(in.Name, 40) && validText(in.Reason, 200) &&
		validGroup(in.Group) && validStatus(in.Status) && validDraftRates(in.MarginRate, in.OpenRate, in.CloseRate, in.TodayRate)
}

func validDraftRates(margin, open, close, today string) bool {
	return ratePattern.MatchString(margin) && strings.Trim(margin, "0.") != "" &&
		ratePattern.MatchString(open) && ratePattern.MatchString(close) && ratePattern.MatchString(today)
}

func (a accounts) create(c *gin.Context) { a.change(c, false) }
func (a accounts) update(c *gin.Context) { a.change(c, true) }

func (a accounts) change(c *gin.Context, existing bool) {
	var in accountInput
	if !readBody(c, &in) {
		return
	}
	if !in.valid() || existing && (in.ID != c.Param("id") || in.Version <= 0) || !existing && in.Version != 0 {
		fail(c, 400, "请核对账户、费率、版本与操作原因")
		return
	}
	var saved account
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		var err error
		saved, err = saveAccount(ctx, tx, in, actor(c), existing, nil)
		return err
	})
	saved.restrict(actor(c))
	accountResult(c, err, saved)
}

type accountError string

func (e accountError) Error() string { return string(e) }

func accountResult(c *gin.Context, err error, result any) {
	var pg *pgconn.PgError
	var invalid accountError
	errors.As(err, &pg)
	switch {
	case errors.Is(err, errScope):
		fail(c, 403, "无权管理目标组或关联账户")
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 404, "账户或记录不存在")
	case errors.Is(err, errVersion):
		fail(c, 409, "记录已被修改，请刷新后核对")
	case errors.As(err, &invalid):
		fail(c, 400, invalid.Error())
	case pg != nil && pg.Code == "23505":
		fail(c, 409, "账户编号、名称或绑定已存在")
	case pg != nil && pg.Code == "23503":
		fail(c, 400, "请核对账户组、模板或关联账户")
	case pg != nil && (pg.Code == "40P01" || pg.Code == "40001"):
		fail(c, 409, "其他操作正在修改关联资料，请刷新后核对")
	case err != nil:
		internal(c, err)
	default:
		c.JSON(200, result)
	}
}

func accountByID(ctx context.Context, tx pgx.Tx, p principal, id string, lock bool) (account, error) {
	q := "SELECT " + accountFields + " FROM manager_accounts WHERE " + accountScopeSQL + " AND id=$4"
	if lock {
		q += " FOR UPDATE"
	}
	return scanAccount(tx.QueryRow(ctx, q, append(p.scopeArgs(), id)...))
}

func editableAccount(ctx context.Context, tx pgx.Tx, p principal, id string, version int64) (account, error) {
	current, err := accountByID(ctx, tx, p, id, true)
	if err != nil {
		return account{}, err
	}
	if current.Version != version {
		return account{}, errVersion
	}
	if current.Status == "已销户" {
		return account{}, accountError("已销户账户不能再修改")
	}
	return current, nil
}

func saveAccount(ctx context.Context, tx pgx.Tx, in accountInput, user principal, existing bool, template *accountTemplate) (account, error) {
	var before *accountConfig
	action := "新增账户"
	var saved account
	parent := ""
	if existing {
		old, err := editableAccount(ctx, tx, user, in.ID, in.Version)
		if err != nil {
			return account{}, err
		}
		if old.Group != in.Group && (!user.managesGroup(old.Group) || !user.managesGroup(in.Group)) {
			return account{}, errScope
		}
		if in.Level == "" {
			in.Level = old.Level
		}
		if in.Purpose == "" {
			in.Purpose = old.Purpose
		}
		if in.Type == "" {
			in.Type = old.Type
		}
		parent = old.Parent
		if in.Parent != nil {
			parent = *in.Parent
		}
		if old.Parent != "" && !user.includesAccount(old.Parent, old.Group) && (parent != old.Parent || in.Status == "已销户") {
			return account{}, errScope
		}
		if old.Level != in.Level || old.Group != in.Group || parent != old.Parent || in.Status == "已销户" {
			run, _, _ := runtimeSource()
			var used bool
			if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_account_routes WHERE master=$1)
  OR EXISTS(SELECT FROM manager_trade_links WHERE account_id=$1 AND run=$2)
  OR EXISTS(SELECT FROM manager_fund_requests WHERE (account_id=$1 OR peer_id=$1) AND state='pending')
  OR EXISTS(SELECT FROM manager_book_modes WHERE account_id=$1)`, old.ID, run).Scan(&used); err != nil {
				return account{}, err
			}
			if used {
				return account{}, accountError("存在路由、交易编号、结算账簿或待审资金，无法变更归属或销户")
			}
			if old.Level != in.Level || in.Status == "已销户" {
				if _, err := tx.Exec(ctx, "DELETE FROM manager_family_policy WHERE master=$1", old.ID); err != nil {
					return account{}, err
				}
			}
		}
		if err := checkTransition(ctx, tx, old, in); err != nil {
			return account{}, err
		}
		if in.Status == "已销户" {
			parent = ""
		}
		before = &old.accountConfig
		action = "修改账户"
	} else {
		if !user.managesGroup(in.Group) {
			return account{}, errScope
		}
		if !openStatus(in.Status) {
			return account{}, accountError("新账户不能直接停用或销户")
		}
		in.Level, in.Purpose = openingClassification(in.Level, in.Purpose)
		if in.Type == "" {
			in.Type = "模拟"
		}
		if in.Parent != nil {
			parent = *in.Parent
		}
	}
	if !validAccountType(in.Type) || !validAccountLevel(in.Level) || !validAccountPurpose(in.Purpose) || (in.Level == "子账户" && in.Status != "已销户") != (parent != "") {
		return account{}, accountError("请核对主子关系、账户用途、类型及上级主账户")
	}
	if parent != "" && (before == nil || parent != before.Parent) {
		if !idPattern.MatchString(parent) || parent == in.ID {
			return account{}, accountError("请核对主账户编号，不能以自身为上级")
		}
		if !user.includesAccount(parent, in.Group) {
			return account{}, errScope
		}
		// Lock the related row until commit so its level, group and lifecycle
		// cannot change concurrently with creation of this link.
		var ok bool
		err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_accounts WHERE id=$1 AND group_name=$2
            AND level='主账户' AND status<>'已销户' FOR SHARE)`, parent, in.Group).Scan(&ok)
		if err != nil {
			return account{}, err
		}
		if !ok {
			return account{}, accountError("请选择同组有效的主账户")
		}
		if before != nil {
			var conflict bool
			if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_account_counters WHERE account_id=$1) AND EXISTS(SELECT FROM manager_account_routes WHERE master=$2)`, in.ID, parent).Scan(&conflict); err != nil {
				return account{}, err
			}
			if conflict {
				return account{}, accountError("请先解除本户旧柜台映射")
			}
		}
	}
	args := []any{in.ID, in.Name, in.Group, in.Status, in.MarginRate, in.OpenRate, in.CloseRate, in.TodayRate, in.Level, in.Type, parent, in.Purpose}
	query := `UPDATE manager_accounts SET name=$2,group_name=$3,status=$4,margin_rate=$5::text::numeric,
        open_rate=$6::text::numeric,close_rate=$7::text::numeric,today_rate=$8::text::numeric,
        level=$9,account_type=$10,parent_id=nullif($11,''),purpose=$12,version=version+1 WHERE id=$1`
	if !existing {
		query = `INSERT INTO manager_accounts(id,name,group_name,status,margin_rate,open_rate,close_rate,today_rate,
            level,account_type,parent_id,purpose,template_name,template_version)
            VALUES ($1,$2,$3,$4,$5::text::numeric,$6::text::numeric,$7::text::numeric,$8::text::numeric,
                $9,$10,nullif($11,''),$12,$13,$14)`
		if template != nil {
			args = append(args, template.Name, template.Version)
			action = "模板开户"
		} else {
			args = append(args, nil, nil)
		}
	}
	saved, err := scanAccount(tx.QueryRow(ctx, query+" RETURNING "+accountFields, args...))
	if err != nil {
		return account{}, err
	}
	// Explicit master accounts start closed to direct trading, including
	// when promoted from an existing child. Never rewrite migrated bindings.
	if saved.Level == "主账户" && (before == nil || before.Level != saved.Level) {
		if _, err := tx.Exec(ctx, "INSERT INTO manager_family_policy(master,direct) VALUES($1,false) ON CONFLICT DO NOTHING", saved.ID); err != nil {
			return account{}, err
		}
	}
	if !existing && runtimeDay != "" {
		var configured bool
		if err := tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_ops_currency WHERE code='CNY' AND digits IS NOT NULL FOR SHARE)").Scan(&configured); err != nil {
			return account{}, err
		}
		if !configured {
			return account{}, accountError("请先在基础资料配置人民币 CNY 的精度与舍入规则")
		}
		if _, err := tx.Exec(ctx, `INSERT INTO manager_fund_balances(account_id,currency,day,opening_balance,balance,equity,margin,frozen_margin,frozen_fee,held,fee,pnl)
 VALUES($1,'CNY',$2::date,0,0,0,0,0,0,0,0,0)`, in.ID, runtimeDay); err != nil {
			return account{}, err
		}
	}
	if existing && (in.Status == "已冻结" || in.Status == "已停用" || in.Status == "已销户") {
		if _, err := tx.Exec(ctx, `WITH stopped AS (
            UPDATE manager_account_terminals SET online=false WHERE account_id=$1 AND online RETURNING account_id,id)
            INSERT INTO manager_account_events(account_id,terminal,action)
            SELECT account_id,id,$2 FROM stopped`, in.ID, in.Status+" · 自动下线"); err != nil {
			return account{}, err
		}
	}
	return saved, audit(ctx, tx, user.Username, action, in.ID, in.Reason, before, saved.accountConfig)
}

func checkTransition(ctx context.Context, tx pgx.Tx, old account, in accountInput) error {
	closing := in.Status == "已销户"
	if old.Status == "已停用" && !closing && in.Status != "已冻结" {
		return accountError("已停用账户只能先恢复为已冻结，或办理销户")
	}
	if closing && (old.Status != "已停用" || old.Equity != "0.00" || old.Margin != "0.00") {
		return accountError("销户前请先停用账户，并确认权益、保证金均为零")
	}
	if closing {
		var blocked bool
		err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_fund_requests
            WHERE (account_id=$1 OR peer_id=$1) AND state='pending') OR
            EXISTS(SELECT FROM manager_fund_balances WHERE account_id=$1 AND
            (balance<>0 OR equity<>0 OR margin<>0 OR held<>0 OR frozen_margin<>0 OR frozen_fee<>0))`, old.ID).Scan(&blocked)
		if err != nil {
			return err
		}
		if blocked {
			return accountError("所有币种余额、占用及未决资金事项清理后才能销户")
		}
	}
	if !closing && old.Group == in.Group && old.Level == in.Level && old.Purpose == in.Purpose {
		return nil
	}
	var children, funds, online bool
	err := tx.QueryRow(ctx, `SELECT
        EXISTS(SELECT FROM manager_accounts WHERE parent_id=$1),
        EXISTS(SELECT FROM manager_account_funds WHERE account_id=$1 OR fund_id=$1),
        EXISTS(SELECT FROM manager_account_terminals WHERE account_id=$1 AND online)`, old.ID).Scan(&children, &funds, &online)
	if err != nil {
		return err
	}
	moving := old.Group != in.Group
	if children && (closing || moving || old.Level != in.Level) || moving && old.Parent != "" {
		return accountError("请先解除主子账户关系")
	}
	if funds && (closing || moving || old.Purpose != in.Purpose) {
		return accountError("请先解除资金账户绑定")
	}
	if closing && online {
		return accountError("销户前请先下线全部模拟终端")
	}
	return nil
}
