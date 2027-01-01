package main

import (
	"context"
	_ "embed"
	"errors"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed fund.sql
var fundSchema string

type fundService struct{ db *pgxpool.Pool }
type fundError string

func (e fundError) Error() string { return string(e) }

var errFundChanged = errors.New("fund input changed")

func registerFunds(r *gin.RouterGroup, db *pgxpool.Pool) {
	s := fundService{db}
	read := r.Group("/funds", require("accounts.read"), require("funds.read"))
	read.GET("/balances", s.balances)
	read.GET("/currencies", s.currencies)
	read.GET("/requests", s.requests)
	read.POST("/preview", s.submit(true))
	read.POST("/requests", s.submit(false))
	read.POST("/requests/:id/review", require("review"), s.review)
}

func fundFailure(c *gin.Context, err error) {
	var invalid fundError
	var pg *pgconn.PgError
	errors.As(err, &pg)
	switch {
	case errors.Is(err, errScope):
		fail(c, 403, "无权处理相关账户、资金类型或复核本人申请")
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 404, "未找到可见账户或申请")
	case errors.Is(err, errCurrencyRule):
		fail(c, 400, errCurrencyRule.Error())
	case errors.Is(err, errFundChanged) || pg != nil && (pg.Code == "23505" || pg.Code == "40P01" || pg.Code == "40001"):
		fail(c, 409, "资金、授权或申请记录已变化，请刷新并核对后再操作")
	case errors.As(err, &invalid):
		fail(c, 400, invalid.Error())
	default:
		internal(c, err)
	}
}

type fundBalance struct {
	Account        string  `json:"account"`
	Currency       string  `json:"currency"`
	OpeningBalance *string `json:"openingBalance"`
	PrevEquity     *string `json:"prevEquity"`
	Balance        string  `json:"balance"`
	Equity         string  `json:"equity"`
	Margin         string  `json:"margin"`
	FrozenMargin   string  `json:"frozenMargin"`
	FrozenFee      string  `json:"frozenFee"`
	Held           string  `json:"held"`
	Available      string  `json:"available"`
	Allocated      string  `json:"allocated"`
	Spendable      string  `json:"spendable"`
	Fee            string  `json:"fee"`
	Realized       *string `json:"realized"`
	Unrealized     *string `json:"unrealized"`
	PnL            string  `json:"pnl"`
	Version        int64   `json:"version"`
	UpdatedAt      string  `json:"updatedAt"`
}

const fundBalanceFields = `account_id,currency,opening_balance::text,prev_equity::text,balance::text,equity::text,margin::text,
    frozen_margin::text,frozen_fee::text,held::text,available::text,allocated::text,(available-allocated)::text,fee::text,realized::text,unrealized::text,pnl::text,version,
    to_char(updated_at AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"')`

type fundRequest struct {
	ID            string `json:"id"`
	ClientID      string `json:"clientId"`
	Day           string `json:"day"`
	Kind          string `json:"kind"`
	Account       string `json:"account"`
	Currency      string `json:"currency"`
	Amount        string `json:"amount"`
	Peer          string `json:"peer"`
	PeerCurrency  string `json:"peerCurrency"`
	PeerAmount    string `json:"peerAmount"`
	OriginalID    string `json:"originalId"`
	State         string `json:"state"`
	Reason        string `json:"reason"`
	Applicant     string `json:"applicant"`
	SubmittedAt   string `json:"submittedAt"`
	Reviewer      string `json:"reviewer"`
	ReviewNote    string `json:"reviewNote"`
	ReviewedAt    string `json:"reviewedAt"`
	FXRate        string `json:"fxRate"`
	FXVersion     int64  `json:"fxVersion"`
	TwoStage      bool   `json:"twoStage"`
	FirstReviewer string `json:"firstReviewer"`
	FirstNote     string `json:"firstNote"`
	FirstAt       string `json:"firstAt"`
	CanReverse    bool   `json:"canReverse"`
}

const fundRequestFields = `f.id::text,f.client_id,to_char(f.day,'YYYY-MM-DD'),f.kind,f.account_id,f.currency,f.amount::text,
    f.peer_id,f.peer_currency,f.peer_amount::text,coalesce(f.original_id::text,''),f.state,f.reason,f.applicant,
    to_char(f.submitted_at AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"'),f.reviewer,f.review_note,
    coalesce(to_char(f.reviewed_at AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"'),''),
    coalesce(f.fx_rate::text,''),coalesce(f.fx_version,0),
    coalesce((f.plan->>'twoStage')::boolean,false),coalesce(f.plan->>'firstReviewer',''),
    coalesce(f.plan->>'firstNote',''),coalesce(f.plan->>'firstAt',''),
    (f.state='approved' AND f.original_id IS NULL AND NOT EXISTS(
       SELECT FROM manager_fund_requests rev WHERE rev.original_id=f.id AND rev.state<>'rejected'))`

const fundRequestScope = ` FROM manager_fund_requests f WHERE
    EXISTS(SELECT FROM manager_accounts WHERE id=f.account_id AND ` + accountScopeSQL + `)
    AND (f.peer_id='' OR EXISTS(SELECT FROM manager_accounts WHERE id=f.peer_id AND ` + accountScopeSQL + `))`

// The count, rows and any account or permission details come from one snapshot.
func (s fundService) page(c *gin.Context, read func(context.Context, pgx.Tx, int, int) (any, int, gin.H, error)) {
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	ctx := c.Request.Context()
	var response gin.H
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		rows, total, meta, err := read(ctx, tx, size, offset)
		if err != nil {
			return err
		}
		response = gin.H{"items": rows, "total": total, "page": 1 + offset/size, "size": size}
		for k, v := range meta {
			response[k] = v
		}
		return nil
	})
	if err != nil {
		fundFailure(c, err)
		return
	}
	c.JSON(200, response)
}

func (s fundService) balances(c *gin.Context) {
	account, currency := c.Query("account"), c.Query("currency")
	if !idPattern.MatchString(account) || currency != "" && !opsCurrency.MatchString(currency) {
		fail(c, 400, "请核对账户编号和币种")
		return
	}
	s.page(c, func(ctx context.Context, tx pgx.Tx, size, offset int) (any, int, gin.H, error) {
		a, err := accountByID(ctx, tx, actor(c), account, false)
		if err != nil {
			return nil, 0, nil, err
		}
		grant, err := currentMandate(ctx, tx, account, tradeDay)
		if err != nil {
			return nil, 0, nil, err
		}
		permitted := func(action string) bool {
			return mandateStatus(a.Status, action, "") == "" && grant != nil && grant.Policy.grants(action)
		}
		const from = ` FROM manager_fund_balances WHERE account_id=$1 AND day=$2 AND ($3::text='' OR currency=$3)`
		var total int
		if err := tx.QueryRow(ctx, "SELECT count(*)"+from, account, tradeDay, currency).Scan(&total); err != nil {
			return nil, 0, nil, err
		}
		rows, err := tx.Query(ctx, "SELECT "+fundBalanceFields+from+" ORDER BY currency LIMIT $4 OFFSET $5", account, tradeDay, currency, size, offset)
		if err != nil {
			return nil, 0, nil, err
		}
		balances, err := pgx.CollectRows(rows, pgx.RowToStructByPos[fundBalance])
		meta := gin.H{"day": tradeDay, "accountVersion": a.Version, "status": a.Status, "deposit": permitted("deposit"), "withdraw": permitted("withdraw")}
		return balances, total, meta, err
	})
}

func (s fundService) currencies(c *gin.Context) {
	q := strings.TrimSpace(c.Query("q"))
	if q != "" && !validText(q, 80) {
		fail(c, 400, "请核对币种查询条件")
		return
	}
	type currency struct {
		Code     string `json:"code"`
		Name     string `json:"name"`
		Digits   int    `json:"digits"`
		Rounding string `json:"rounding"`
	}
	s.page(c, func(ctx context.Context, tx pgx.Tx, size, offset int) (any, int, gin.H, error) {
		const from = ` FROM manager_ops_currency WHERE digits IS NOT NULL AND rounding IS NOT NULL AND (code<>'CNY' OR digits=2)
          AND strpos(lower(code||' '||name),lower($1))>0`
		var total int
		if err := tx.QueryRow(ctx, "SELECT count(*)"+from, q).Scan(&total); err != nil {
			return nil, 0, nil, err
		}
		rows, err := tx.Query(ctx, "SELECT code,name,digits,rounding"+from+" ORDER BY code LIMIT $2 OFFSET $3", q, size, offset)
		if err != nil {
			return nil, 0, nil, err
		}
		result, err := pgx.CollectRows(rows, pgx.RowToStructByPos[currency])
		return result, total, nil, err
	})
}

func fundKind(v string) bool {
	switch v {
	case "deposit", "withdraw", "transfer", "allocation", "convert", "adjust", "fee", "correction", "reversal":
		return true
	}
	return false
}

func (s fundService) requests(c *gin.Context) {
	focus, ok := approvalFocus(c)
	if !ok {
		return
	}
	account, currency, kind, state := c.Query("account"), c.Query("currency"), c.Query("kind"), c.Query("state")
	if account != "" && !idPattern.MatchString(account) || currency != "" && !opsCurrency.MatchString(currency) || kind != "" && !fundKind(kind) ||
		state != "" && state != "pending" && state != "approved" && state != "rejected" {
		fail(c, 400, "请核对申请筛选条件")
		return
	}
	s.page(c, func(ctx context.Context, tx pgx.Tx, size, offset int) (any, int, gin.H, error) {
		const from = fundRequestScope + `
            AND (($4::text='' OR f.account_id=$4) AND ($5::text='' OR f.currency=$5)
              OR f.peer_id<>'' AND ($4::text='' OR f.peer_id=$4) AND ($5::text='' OR f.peer_currency=$5))
            AND ($6::text='' OR f.kind=$6) AND ($7::text='' OR f.state=$7) AND ($8::bigint=0 OR f.id=$8)`
		args := append(actor(c).scopeArgs(), account, currency, kind, state, focus)
		var total int
		if err := tx.QueryRow(ctx, "SELECT count(*)"+from, args...).Scan(&total); err != nil {
			return nil, 0, nil, err
		}
		rows, err := tx.Query(ctx, "SELECT "+fundRequestFields+from+" ORDER BY f.id DESC LIMIT $9 OFFSET $10", append(args, size, offset)...)
		if err != nil {
			return nil, 0, nil, err
		}
		requests, err := pgx.CollectRows(rows, pgx.RowToStructByPos[fundRequest])
		return requests, total, nil, err
	})
}
