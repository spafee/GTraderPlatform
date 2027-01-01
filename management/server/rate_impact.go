package main

import (
	"context"
	"errors"
	"math/big"
	"strconv"

	"github.com/jackc/pgx/v5"
)

type rateImpact struct {
	Batch       string     `json:"batch"`
	Before      rateResult `json:"before"`
	After       rateResult `json:"after"`
	MarginDelta string     `json:"marginDelta,omitempty"`
	FeeDelta    string     `json:"feeDelta,omitempty"`
}

// Both quotes see the same read-only transaction. The draft participates in
// revision selection before expiry filtering, just as it would after approval.
func previewRateChange(ctx context.Context, tx pgx.Tx, p principal, in rateTrial, id int64) (rateImpact, error) {
	var out rateImpact
	var state string
	err := tx.QueryRow(ctx, "SELECT b.state"+rateVisible+" AND b.id=$4", append(p.scopeArgs(), id)...).Scan(&state)
	if errors.Is(err, pgx.ErrNoRows) {
		return out, rateIssue{404, "申请不存在或超出账户范围"}
	}
	if err != nil {
		return out, err
	}
	if state != "pending" {
		return out, rateIssue{409, "申请已处理，请刷新后重新试算"}
	}
	out.Batch = strconv.FormatInt(id, 10)
	if out.Before, err = quoteRateVersion(ctx, tx, in, 0); err != nil {
		return out, err
	}
	if out.After, err = quoteRateVersion(ctx, tx, in, id); err != nil {
		return out, err
	}
	delta := func(a, b rateQuote) (string, error) {
		if a.Amount == "" || b.Amount == "" {
			return "", nil
		}
		return moneyText(new(big.Rat).Sub(rateNumber(b.Amount), rateNumber(a.Amount)), out.After.Digits, out.After.Rounding)
	}
	if out.MarginDelta, err = delta(out.Before.Margin, out.After.Margin); err != nil {
		return out, err
	}
	out.FeeDelta, err = delta(out.Before.Fee, out.After.Fee)
	return out, err
}
