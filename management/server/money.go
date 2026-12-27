package main

import (
	"context"
	"errors"
	"math/big"
	"strings"

	"github.com/jackc/pgx/v5"
)

// Read the currency rule in the same transaction as the amount and rate.
// An unknown currency or an incomplete migrated rule cannot authorize posting.
var errCurrencyRule = errors.New("币种结算精度或取整方式不可用")

func currencyRule(ctx context.Context, tx pgx.Tx, code string) (int, string, error) {
	var digits int
	var rounding string
	err := tx.QueryRow(ctx, `SELECT digits,rounding FROM manager_ops_currency WHERE code=$1 AND digits IS NOT NULL AND rounding IS NOT NULL`, code).Scan(&digits, &rounding)
	if errors.Is(err, pgx.ErrNoRows) {
		return 0, "", errCurrencyRule
	}
	return digits, rounding, err
}

// moneyText rounds once at the currency boundary. Remainders and ties are
// computed exactly; negative values use the same magnitude rule as positives.
func moneyText(amount *big.Rat, digits int, rounding string) (string, error) {
	if amount == nil || digits < 0 || digits > 8 {
		return "", errCurrencyRule
	}
	scale := new(big.Int).Exp(big.NewInt(10), big.NewInt(int64(digits)), nil)
	scaled := new(big.Int).Mul(new(big.Int).Abs(amount.Num()), scale)
	rem := new(big.Int)
	units, _ := new(big.Int).QuoRem(scaled, amount.Denom(), rem)
	switch rounding {
	case "half_up", "half_even":
		cmp := rem.Lsh(rem, 1).Cmp(amount.Denom())
		if cmp > 0 || cmp == 0 && (rounding == "half_up" || units.Bit(0) == 1) {
			units.Add(units, big.NewInt(1))
		}
	case "truncate":
	default:
		return "", errCurrencyRule
	}
	text := units.String()
	if digits > 0 {
		if len(text) <= digits {
			text = strings.Repeat("0", digits+1-len(text)) + text
		}
		cut := len(text) - digits
		text = text[:cut] + "." + text[cut:]
	}
	if amount.Sign() < 0 && units.Sign() != 0 {
		return "-" + text, nil
	}
	return text, nil
}
