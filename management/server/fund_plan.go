package main

import (
	"context"
	"errors"
	"math/big"
	"regexp"
	"slices"
	"strconv"
	"strings"

	"github.com/jackc/pgx/v5"
)

// A posting plan contains at most two independent books. The debit, if any,
// is always first. A trader binding never redirects a posting to a fund ID.
type fundLeg struct {
	Account         string `json:"account"`
	Currency        string `json:"currency"`
	Delta           string `json:"delta"`
	Fee             string `json:"fee"`
	CurrencyVersion int64  `json:"currencyVersion"`
}
type fundPlan struct {
	TwoStage   bool      `json:"twoStage,omitempty"`
	Legs       []fundLeg `json:"legs"`
	Mandate    string    `json:"mandate"`
	GrantID    string    `json:"grantId"`
	Allocation bool      `json:"allocation"`
}
type fundInput struct {
	ClientID     string `json:"clientId"`
	Kind         string `json:"kind"`
	Account      string `json:"account"`
	Currency     string `json:"currency"`
	Amount       string `json:"amount"`
	Peer         string `json:"peer"`
	PeerCurrency string `json:"peerCurrency"`
	OriginalID   string `json:"originalId"`
	Reason       string `json:"reason"`
	Token        string `json:"token"`
}

var fundClientID = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9_-]{7,63}$`)
var fundAmount = regexp.MustCompile(`^-?(0|[1-9][0-9]{0,14})(\.[0-9]{1,8})?$`)

func validFundID(id string) bool {
	n, err := strconv.ParseInt(id, 10, 64)
	return err == nil && n > 0 && strconv.FormatInt(n, 10) == id
}
func (i *fundInput) valid() bool {
	i.Reason = strings.TrimSpace(i.Reason)
	if !fundClientID.MatchString(i.ClientID) || !fundKind(i.Kind) || !validText(i.Reason, 200) {
		return false
	}
	if i.Kind == "reversal" {
		return validFundID(i.OriginalID) && i.Account == "" && i.Currency == "" && i.Amount == "" && i.Peer == "" && i.PeerCurrency == ""
	}
	if i.OriginalID != "" || !idPattern.MatchString(i.Account) || !opsCurrency.MatchString(i.Currency) || !fundAmount.MatchString(i.Amount) ||
		strings.Trim(i.Amount, "-0.") == "" || strings.HasPrefix(i.Amount, "-") && i.Kind != "adjust" && i.Kind != "correction" {
		return false
	}
	switch i.Kind {
	case "transfer", "allocation":
		return idPattern.MatchString(i.Peer) && i.Peer != i.Account && i.PeerCurrency == ""
	case "convert":
		return i.Peer == "" && opsCurrency.MatchString(i.PeerCurrency) && i.PeerCurrency != i.Currency
	default:
		return i.Peer == "" && i.PeerCurrency == ""
	}
}

func negFundValue(value string) string {
	if strings.Trim(value, "0.-") == "" {
		return "0"
	}
	if value[0] == '-' {
		return value[1:]
	}
	return "-" + value
}
func (p fundPlan) hold() string {
	if len(p.Legs) > 0 && strings.HasPrefix(p.Legs[0].Delta, "-") {
		return p.Legs[0].Delta[1:]
	}
	return "0"
}

func newFundPlan(ctx context.Context, tx pgx.Tx, p principal, i fundInput) (fundRequest, fundPlan, error) {
	q := fundRequest{Day: tradeDay, ClientID: i.ClientID, Kind: i.Kind, Reason: i.Reason, Applicant: p.Username, State: "pending",
		OriginalID: i.OriginalID, Account: i.Account, Currency: i.Currency, PeerAmount: "0"}
	var plan fundPlan
	if i.Kind == "reversal" {
		// Reverse exactly what was posted, including both rounded FX amounts.
		// Never reconstruct a historical leg from today's exchange rate.
		original, old, err := readFundRequest(ctx, tx, p, i.OriginalID, true)
		if err != nil {
			return q, plan, err
		}
		if !original.CanReverse || len(old.Legs) == 0 {
			return q, plan, errFundChanged
		}
		plan = old
		slices.Reverse(plan.Legs)
		for k, l := range plan.Legs {
			plan.Legs[k].Delta = negFundValue(l.Delta)
			plan.Legs[k].Fee = negFundValue(l.Fee)
		}
		if old.Mandate == "withdraw" {
			plan.Mandate = "deposit"
		} else if old.Mandate == "deposit" {
			plan.Mandate = "withdraw"
		}
		plan.GrantID = ""
		q.Account, q.Currency = plan.Legs[0].Account, plan.Legs[0].Currency
		if len(plan.Legs) == 2 {
			q.Peer, q.PeerCurrency = plan.Legs[1].Account, plan.Legs[1].Currency
		}
		q.FXRate, q.FXVersion = original.FXRate, original.FXVersion
		return q, plan, nil
	}
	line := fundLeg{Account: i.Account, Currency: i.Currency, Delta: i.Amount, Fee: "0"}
	switch i.Kind {
	case "deposit", "withdraw":
		plan.Mandate = i.Kind
		if i.Kind == "withdraw" {
			line.Delta = negFundValue(i.Amount)
		}
	case "fee":
		line.Delta = negFundValue(i.Amount)
		line.Fee = i.Amount
	case "transfer", "allocation", "convert":
		line.Delta = negFundValue(i.Amount)
		plan.Allocation = i.Kind == "allocation"
		q.Peer, q.PeerCurrency = i.Peer, i.Currency
		if i.Kind == "convert" {
			q.Peer, q.PeerCurrency = i.Account, i.PeerCurrency
		}
	}
	plan.Legs = []fundLeg{line}
	if q.Peer != "" {
		plan.Legs = append(plan.Legs, fundLeg{Account: q.Peer, Currency: q.PeerCurrency, Delta: i.Amount, Fee: "0"})
	}
	return q, plan, nil
}

// Each mutation locks the same ordered set of account rows before currency
// rules or balances. This serializes transfers, account edits and closures.
func lockFundAccounts(ctx context.Context, tx pgx.Tx, user principal, q fundRequest) (map[string]account, error) {
	ids := []string{q.Account}
	if q.Peer != "" && q.Peer != q.Account {
		ids = append(ids, q.Peer)
	}
	slices.Sort(ids)
	rows := map[string]account{}
	for _, id := range ids {
		a, err := accountByID(ctx, tx, user, id, true)
		if err != nil {
			return nil, err
		}
		rows[id] = a
	}
	return rows, nil
}

func fundPolicy(ctx context.Context, tx pgx.Tx, q fundRequest, plan *fundPlan, rows map[string]account) error {
	if q.Day != tradeDay {
		return errFundChanged
	}
	for _, a := range rows {
		if msg := mandateStatus(a.Status, q.Kind, ""); msg != "" {
			return fundError(msg)
		}
	}
	if plan.Allocation && rows[q.Account].Parent != q.Peer && rows[q.Peer].Parent != q.Account {
		return fundError("主子划拨须为直接关联的主账户与子账户")
	}
	if plan.Mandate != "" {
		grant, err := currentMandate(ctx, tx, q.Account, q.Day)
		if err != nil {
			return err
		}
		if grant == nil || !grant.Policy.grants(plan.Mandate) {
			return fundError("该账户在业务日缺少相应的出入金授权")
		}
		if plan.GrantID != "" && plan.GrantID != grant.ID {
			return errFundChanged
		}
		plan.GrantID = grant.ID
	}
	return nil
}

type fundRule struct {
	digits   int
	rounding string
	version  int64
}

// Validate source/target rules under shared locks, and capture the exact
// settlement quote in the submitted request. No inverse or category fallback.
func priceFundPlan(ctx context.Context, tx pgx.Tx, q *fundRequest, plan *fundPlan, approving bool) error {
	rules := map[string]fundRule{}
	codes := []string{q.Currency}
	if q.PeerCurrency != "" && q.PeerCurrency != q.Currency {
		codes = append(codes, q.PeerCurrency)
	}
	slices.Sort(codes)
	for _, code := range codes {
		var r fundRule
		err := tx.QueryRow(ctx, "SELECT version FROM manager_ops_currency WHERE code=$1 FOR SHARE", code).Scan(&r.version)
		if errors.Is(err, pgx.ErrNoRows) {
			return errCurrencyRule
		}
		if err != nil {
			return err
		}
		r.digits, r.rounding, err = currencyRule(ctx, tx, code)
		if err != nil {
			return err
		}
		if code == "CNY" && r.digits != 2 {
			return errCurrencyRule
		}
		rules[code] = r
	}
	if q.Kind == "convert" {
		var fx string
		var version int64
		err := tx.QueryRow(ctx, `SELECT rate::text,version FROM manager_ops_fx
          WHERE base=$1 AND quote=$2 AND day=$3 AND basis='settlement' FOR SHARE`, q.Currency, q.PeerCurrency, q.Day).Scan(&fx, &version)
		if errors.Is(err, pgx.ErrNoRows) {
			return fundError("缺少当日指定方向的结算汇率")
		}
		if err != nil {
			return err
		}
		if approving && (q.FXVersion != version || q.FXRate != fx) {
			return errFundChanged
		}
		q.FXVersion, q.FXRate = version, fx
		amount, _ := new(big.Rat).SetString(plan.hold())
		rate, _ := new(big.Rat).SetString(fx)
		rule := rules[q.PeerCurrency]
		credit, err := moneyText(amount.Mul(amount, rate), rule.digits, rule.rounding)
		if err != nil {
			return err
		}
		if !fundAmount.MatchString(credit) || strings.Trim(credit, "0.") == "" {
			return fundError("换汇后金额为零或超出范围")
		}
		if approving && credit != plan.Legs[1].Delta {
			return errFundChanged
		}
		plan.Legs[1].Delta = credit
	}
	for k := range plan.Legs {
		l := &plan.Legs[k]
		r := rules[l.Currency]
		if approving && l.CurrencyVersion != r.version {
			return errFundChanged
		}
		l.CurrencyVersion = r.version
		_, fraction, _ := strings.Cut(l.Delta, ".")
		if len(fraction) > r.digits {
			return fundError("金额小数位数超过币种精度")
		}
		n, ok := new(big.Rat).SetString(l.Delta)
		if !ok || n.Sign() == 0 {
			return fundError("请核对变动金额")
		}
		text, err := moneyText(n, r.digits, r.rounding)
		if err != nil {
			return err
		}
		l.Delta = text
		if l.Fee != "0" {
			l.Fee = negFundValue(text)
		}
	}
	q.Amount = plan.Legs[0].Delta
	if q.Kind != "adjust" && q.Kind != "correction" && q.Kind != "reversal" {
		q.Amount = strings.TrimPrefix(q.Amount, "-")
	}
	if len(plan.Legs) > 1 {
		q.PeerAmount = plan.Legs[1].Delta
	}
	return nil
}
