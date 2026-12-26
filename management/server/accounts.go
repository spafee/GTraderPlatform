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
	Equity    string  `json:"equity"`
	Margin    string  `json:"margin"`
	Available string  `json:"available"`
	PnL       string  `json:"pnl"`
	Fee       string  `json:"fee"`
	Risk      *string `json:"risk"`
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
type account struct {
	settings
	summary
}
type accountInput struct {
	settings
	Reason string `json:"reason"`
}

const accountFields = `id,name,group_name,status,version,
    margin_rate::text,open_rate::text,close_rate::text,today_rate::text,
    equity::text,margin::text,(equity-margin)::text,pnl::text,fee::text,
    round(margin*100/nullif(equity,0),2)::text`

func scanAccount(row pgx.Row) (account, error) {
	var a account
	err := row.Scan(&a.ID, &a.Name, &a.Group, &a.Status, &a.Version, &a.MarginRate, &a.OpenRate, &a.CloseRate, &a.TodayRate,
		&a.Equity, &a.Margin, &a.Available, &a.PnL, &a.Fee, &a.Risk)
	return a, err
}

var (
	idPattern   = regexp.MustCompile(`^[0-9]{6,18}$`)
	ratePattern = regexp.MustCompile(`^((0|[1-9][0-9]?)(\.[0-9]{1,6})?|100(\.0{1,6})?)$`)
	errVersion  = errors.New("account version conflict")
)

func validGroup(s string) bool {
	return s == "自营交易" || s == "量化策略" || s == "资产管理" || s == "套利对冲"
}
func validStatus(s string) bool { return s == "正常" || s == "只平仓" || s == "已冻结" }
func validText(s string, limit int) bool {
	return s != "" && utf8.RuneCountInString(s) <= limit && strings.IndexFunc(s, unicode.IsControl) < 0
}

func (in *accountInput) valid() bool {
	in.Name = strings.TrimSpace(in.Name)
	in.Reason = strings.TrimSpace(in.Reason)
	return idPattern.MatchString(in.ID) && validText(in.Name, 40) && validText(in.Reason, 200) &&
		validGroup(in.Group) && validStatus(in.Status) && ratePattern.MatchString(in.MarginRate) &&
		strings.Trim(in.MarginRate, "0.") != "" && ratePattern.MatchString(in.OpenRate) &&
		ratePattern.MatchString(in.CloseRate) && ratePattern.MatchString(in.TodayRate)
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
		saved, err = saveAccount(ctx, tx, in, actor(c), existing)
		return err
	})
	var pgErr *pgconn.PgError
	switch {
	case errors.Is(err, errScope):
		fail(c, 403, "无权管理目标账户组")
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 404, "账户不存在")
	case errors.Is(err, errVersion):
		fail(c, 409, "账户已被修改，请刷新后核对")
	case errors.As(err, &pgErr) && pgErr.Code == "23505":
		fail(c, 409, "账户编号已存在")
	case err != nil:
		internal(c, err)
	default:
		c.JSON(200, saved)
	}
}

func saveAccount(ctx context.Context, tx pgx.Tx, in accountInput, user principal, existing bool) (account, error) {
	var before *settings
	action := "新增账户"
	args := []any{in.ID, in.Name, in.Group, in.Status, in.MarginRate, in.OpenRate, in.CloseRate, in.TodayRate}
	query := `INSERT INTO manager_accounts(id,name,group_name,status,margin_rate,open_rate,close_rate,today_rate)
            VALUES($1,$2,$3,$4,$5::text::numeric,$6::text::numeric,$7::text::numeric,$8::text::numeric)`
	if !existing && !user.managesGroup(in.Group) {
		return account{}, errScope
	}
	if existing {
		old, err := scanAccount(tx.QueryRow(ctx, "SELECT "+accountFields+" FROM manager_accounts WHERE id=$1 FOR UPDATE", in.ID))
		if err != nil {
			return account{}, err
		}
		if !user.includesAccount(old.ID, old.Group) {
			return account{}, pgx.ErrNoRows
		}
		if old.Group != in.Group && (!user.managesGroup(old.Group) || !user.managesGroup(in.Group)) {
			return account{}, errScope
		}
		if old.Version != in.Version {
			return account{}, errVersion
		}
		before = &old.settings
		action = "修改账户"
		query = `UPDATE manager_accounts SET name=$2, group_name=$3, status=$4, margin_rate=$5::text::numeric,
        open_rate=$6::text::numeric, close_rate=$7::text::numeric, today_rate=$8::text::numeric,
        version=version+1 WHERE id=$1`
	}
	saved, err := scanAccount(tx.QueryRow(ctx, query+" RETURNING "+accountFields, args...))
	if err != nil {
		return account{}, err
	}
	return saved, audit(ctx, tx, user.Username, action, in.ID, in.Reason, before, saved.settings)
}
