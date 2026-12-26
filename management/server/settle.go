package main

import (
	_ "embed"
	"errors"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed settle.sql
var settlementSchema string

type settlementService struct{ db *pgxpool.Pool }

func registerSettlement(g *gin.RouterGroup, db *pgxpool.Pool) {
	svc := settlementService{db}
	r := g.Group("/settlements", require("settlement.read"), require("trades.read"), require("funds.read"), require("accounts.read"))
	r.GET("/options", svc.options)
	r.GET("", svc.list)
	r.GET("/:id", svc.detail)
	r.GET("/:id/export", require("settlement.export"), svc.export)
	r.POST("/preview", svc.request(true))
	r.POST("", require("settlement.write"), svc.request(false))
	r.POST("/:id/review", require("review"), svc.review)
}

type trialInput struct {
	Day      string `json:"day"`
	Scope    string `json:"scope"`
	Target   string `json:"target"`
	Kind     string `json:"kind"`
	BaseID   string `json:"baseId"`
	Contract string `json:"contract"`
	Price    string `json:"price"`
}
type trialBatch struct {
	trialInput
	ID          string       `json:"id"`
	State       string       `json:"state"`
	Applicant   string       `json:"applicant"`
	Reason      string       `json:"reason"`
	SubmittedAt string       `json:"submittedAt"`
	Reviewer    string       `json:"reviewer"`
	ReviewNote  string       `json:"reviewNote"`
	ReviewedAt  string       `json:"reviewedAt"`
	Summary     trialSummary `json:"summary"`
	Frozen      bool         `json:"frozen"`
}
type trialSummary struct {
	Accounts    int    `json:"accounts"`
	Orders      int    `json:"orders"`
	Fills       int    `json:"fills"`
	Positions   int    `json:"positions"`
	Pending     int    `json:"pending"`
	Abnormal    int    `json:"abnormal"`
	Differences int    `json:"differences"`
	Issues      int    `json:"issues"`
	Quantity    string `json:"quantity"`
	PnL         string `json:"pnl"`
	Margin      string `json:"margin"`
	Fee         string `json:"fee"`
}
type trialCheck struct {
	Name   string `json:"name"`
	Status string `json:"status"`
	Detail string `json:"detail"`
}
type trialIssue struct {
	Account  string `json:"account"`
	Contract string `json:"contract"`
	Code     string `json:"code"`
	Message  string `json:"message"`
}
type trialFill struct {
	Account     string `json:"account"`
	OrderID     string `json:"orderId"`
	FillID      string `json:"fillId"`
	Market      string `json:"market"`
	Contract    string `json:"contract"`
	Side        string `json:"side"`
	Status      string `json:"status"`
	RawQuantity string `json:"rawQuantity"`
	RawPrice    string `json:"rawPrice"`
	Quantity    string `json:"quantity"`
	Price       string `json:"price"`
	Currency    string `json:"currency"`
	Fee         string `json:"fee"`
	FeeSource   string `json:"feeSource"`
}
type trialPosition struct {
	Account      string `json:"account"`
	Market       string `json:"market"`
	Contract     string `json:"contract"`
	Side         string `json:"side"`
	Currency     string `json:"currency"`
	Quantity     string `json:"quantity"`
	AvgPrice     string `json:"avgPrice"`
	Settlement   string `json:"settlement"`
	PriceSource  string `json:"priceSource"`
	Multiplier   string `json:"multiplier"`
	PnL          string `json:"pnl"`
	Margin       string `json:"margin"`
	MarginSource string `json:"marginSource"`
}
type trialBook struct {
	Account    string `json:"account"`
	Currency   string `json:"currency"`
	Balance    string `json:"balance"`
	Equity     string `json:"equity"`
	Available  string `json:"available"`
	Margin     string `json:"margin"`
	Held       string `json:"held"`
	Fee        string `json:"fee"`
	PnL        string `json:"pnl"`
	FXRate     string `json:"fxRate"`
	FXSource   string `json:"fxSource"`
	BaseEquity string `json:"baseEquity"`
	UpdatedAt  string `json:"updatedAt"`
	Reconcile  string `json:"reconcile"`
}
type trialStatement struct {
	Source    string          `json:"source"`
	Day       string          `json:"day"`
	Scope     string          `json:"scope"`
	Target    string          `json:"target"`
	Cutoff    string          `json:"cutoff"`
	AsOf      string          `json:"asOf"`
	Frozen    bool            `json:"frozen"`
	Summary   trialSummary    `json:"summary"`
	Checks    []trialCheck    `json:"checks"`
	Fills     []trialFill     `json:"fills"`
	Positions []trialPosition `json:"positions"`
	Books     []trialBook     `json:"books"`
	Issues    []trialIssue    `json:"issues"`
}

type trialError string

func (e trialError) Error() string { return string(e) }

var errTrialChanged = errors.New("trial snapshot changed")

func trialFail(c *gin.Context, err error) {
	var e trialError
	var pg *pgconn.PgError
	errors.As(err, &pg)
	switch {
	case errors.Is(err, errScope):
		fail(c, 403, "需要完整范围权限，且不能复核本人的申请")
	case errors.As(err, &e):
		fail(c, 400, e.Error())
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 404, "未找到可见批次或指定范围")
	case errors.Is(err, errTrialChanged) || pg != nil && (pg.Code == "23505" || pg.Code == "40001" || pg.Code == "40P01"):
		fail(c, 409, "资料或批次已变更，请刷新后核对最新批准版本和待审记录")
	default:
		internal(c, err)
	}
}

func trialScope(scope string) bool {
	switch scope {
	case "system", "market", "exchange", "group", "account":
		return true
	}
	return false
}

func (in trialInput) validate(p principal) error {
	if !opsDate(in.Day) || !trialScope(in.Scope) {
		return trialError("请核对业务日期与范围")
	}
	switch in.Scope {
	case "account":
		if !idPattern.MatchString(in.Target) {
			return trialError("请填写账户编号")
		}
	case "group":
		if !validGroup(in.Target) {
			return trialError("请指定账户组")
		}
		if !p.managesGroup(in.Target) {
			return errScope
		}
	default:
		if !p.AllAccounts {
			return errScope
		}
		if in.Scope == "system" && in.Target != "" || in.Scope != "system" && !opsCode.MatchString(in.Target) {
			return trialError("请核对系统、市场或交易所范围")
		}
	}
	if in.Kind != "trial" && in.Kind != "recalc" && in.Kind != "correction" ||
		in.Kind == "trial" && in.BaseID != "" || in.Kind != "trial" && !validFundID(in.BaseID) {
		return trialError("请核对试算类型和原批准批次")
	}
	if in.Kind == "correction" {
		if !opsCode.MatchString(in.Contract) || !opsDecimal.MatchString(in.Price) || rateNumber(in.Price).Sign() <= 0 {
			return trialError("请指定合约及有效的正结算价")
		}
	} else if in.Contract != "" || in.Price != "" {
		return trialError("仅价格更正可指定假设结算价")
	}
	return nil
}

func (s settlementService) options(c *gin.Context) {
	p := actor(c)
	var markets, exchanges, groups any
	err := s.db.QueryRow(c.Request.Context(), `SELECT
        coalesce((SELECT jsonb_agg(jsonb_build_object('code',code,'name',regulator) ORDER BY code)
            FROM manager_ops_region WHERE $1::boolean AND code<>'UNKNOWN'),'[]'),
        coalesce((SELECT jsonb_agg(jsonb_build_object('code',code,'name',name) ORDER BY code)
            FROM manager_ops_exchange WHERE $1::boolean),'[]'),
        coalesce((SELECT jsonb_agg(name ORDER BY name) FROM manager_account_groups WHERE $1 OR name=ANY($2::text[])),'[]')`,
		p.AllAccounts, p.Groups).Scan(&markets, &exchanges, &groups)
	if err != nil {
		trialFail(c, err)
		return
	}
	c.JSON(200, gin.H{"markets": markets, "exchanges": exchanges, "groups": groups, "allAccounts": p.AllAccounts})
}
