package main

import (
	"context"
	"errors"
	"math/big"

	"github.com/jackc/pgx/v5"
)

func getFundBook(ctx context.Context, tx pgx.Tx, l fundLeg) (fundBalance, error) {
	rows, err := tx.Query(ctx, "SELECT "+fundBalanceFields+" FROM manager_fund_balances WHERE account_id=$1 AND currency=$2 AND day=$3 FOR UPDATE",
		l.Account, l.Currency, tradeDay)
	if err != nil {
		return fundBalance{}, err
	}
	return pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[fundBalance])
}

func enoughFunds(value, required string) bool {
	a, ok := new(big.Rat).SetString(value)
	b, valid := new(big.Rat).SetString(required)
	return ok && valid && a.Cmp(b) >= 0
}

// Read the books only after locking the exact owning accounts, including a
// not-yet-open foreign book. A credit preview never creates a zero balance.
func planBooks(ctx context.Context, tx pgx.Tx, plan fundPlan, event string) ([]fundBalance, error) {
	books := make([]fundBalance, len(plan.Legs))
	for k, l := range plan.Legs {
		debit := k == 0 && plan.hold() != "0"
		if event == "release" && !debit {
			continue
		}
		b, err := getFundBook(ctx, tx, l)
		if errors.Is(err, pgx.ErrNoRows) {
			if debit || l.Currency == "CNY" {
				return nil, fundError("缺少对应币种余额，无法扣款或冻结")
			}
			if event != "post" {
				continue
			}
			_, err = tx.Exec(ctx, `INSERT INTO manager_fund_balances(account_id,currency,day,opening_balance,balance,equity)
                VALUES($1,$2,$3,0,0,0)`, l.Account, l.Currency, tradeDay)
			if err != nil {
				return nil, err
			}
			b, err = getFundBook(ctx, tx, l)
		}
		if err != nil {
			return nil, err
		}
		if debit {
			switch event {
			case "hold":
				if !enoughFunds(b.Spendable, plan.hold()) {
					return nil, fundError("可用资金不足")
				}
			case "post", "release":
				if !enoughFunds(b.Held, plan.hold()) || event == "post" && !enoughFunds(b.Spendable, "0") {
					return nil, fundError("占用或可用金额不足，保留待核对状态")
				}
			}
		}
		books[k] = b
	}
	return books, nil
}

// Every hold, release and posting atomically updates the currency book, its
// immutable event, and the account's CNY mirror. The caller records the audit
// and final request state in this same transaction.
func postFundEvent(ctx context.Context, tx pgx.Tx, user string, q fundRequest, plan fundPlan, books []fundBalance, event string) error {
	changed := map[string]bool{}
	for k, l := range plan.Legs {
		held, delta, fee := "0", "0", "0"
		if k == 0 && plan.hold() != "0" {
			held = plan.hold()
			if event != "hold" {
				held = negFundValue(held)
			}
		}
		if event == "post" {
			delta, fee = l.Delta, l.Fee
		} else if held == "0" {
			continue
		}
		before := books[k]
		rows, err := tx.Query(ctx, `UPDATE manager_fund_balances SET
            balance=balance+$3::text::numeric,equity=equity+$3::text::numeric,
            held=held+$4::text::numeric,fee=fee+$5::text::numeric,version=version+1,updated_at=clock_timestamp()
            WHERE account_id=$1 AND currency=$2 AND version=$6 AND day=$7 RETURNING `+fundBalanceFields,
			l.Account, l.Currency, delta, held, fee, before.Version, q.Day)
		if err != nil {
			return err
		}
		after, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[fundBalance])
		if err != nil {
			return err
		}
		peer, other := "", ""
		if len(plan.Legs) == 2 {
			peer, other = plan.Legs[1-k].Account, plan.Legs[1-k].Currency
		}
		_, err = tx.Exec(ctx, `INSERT INTO manager_fund_ledger(request_id,day,kind,event,account_id,currency,peer_id,peer_currency,
            delta,held_delta,fee_delta,balance_before,balance_after,equity_before,equity_after,held_before,held_after,
            available_before,available_after,actor)
            VALUES($1::text::bigint,$2,$3,$4,$5,$6,$7,$8,$9::text::numeric,$10::text::numeric,$11::text::numeric,
               $12::text::numeric,$13::text::numeric,$14::text::numeric,$15::text::numeric,$16::text::numeric,
               $17::text::numeric,$18::text::numeric,$19::text::numeric,$20)`,
			q.ID, q.Day, q.Kind, event, l.Account, l.Currency, peer, other, delta, held, fee, before.Balance, after.Balance, before.Equity, after.Equity,
			before.Held, after.Held, before.Available, after.Available, user)
		if err != nil {
			return err
		}
		changed[l.Account] = true
	}
	for id := range changed {
		tag, err := tx.Exec(ctx, `UPDATE manager_accounts a SET equity=b.equity,fee=b.fee,held=b.held,
            frozen_margin=b.frozen_margin,frozen_fee=b.frozen_fee,version=a.version+1,
            allocation_versions=CASE WHEN $3 THEN int8range(
              CASE WHEN a.allocation_versions @> a.version THEN lower(a.allocation_versions) ELSE a.version END,
              a.version+1,'[]') ELSE 'empty'::int8range END
            FROM manager_fund_balances b WHERE a.id=$1 AND b.account_id=a.id AND b.currency='CNY' AND b.day=$2`, id, q.Day, q.Kind == "allocation" && plan.Allocation)
		if err != nil {
			return err
		}
		if tag.RowsAffected() != 1 {
			return errFundChanged
		}
	}
	return nil
}
