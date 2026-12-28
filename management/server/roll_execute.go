package main

import (
	"context"
	"errors"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// These authorizations are rechecked at execution. Disabled operators or
// reduced coverage must not leave an executable automatic plan behind.
func checkRoll(ctx context.Context, tx pgx.Tx, b rollBasis, item rollPlan) (string, error) {
	if reason := b.block(); reason != "" {
		return reason, nil
	}
	current, err := b.key()
	if err != nil {
		return "", err
	}
	expected, err := item.Basis.key()
	if err != nil {
		return "", err
	}
	if current != expected {
		return "已复核的交易日、日历、截止或参数与当前记录不一致", nil
	}
	if item.Proposer == item.Reviewer || item.Reviewer == "" {
		return "缺少独立复核", nil
	}
	for _, grant := range []struct{ user, action string }{{item.Proposer, "settlement.write"}, {item.Reviewer, "review"}} {
		err = releaseGrants(ctx, tx, grant.user, grant.action)
		if errors.Is(err, pgx.ErrNoRows) || errors.Is(err, errRelease) {
			return "申请人或复核人已失去所需授权", nil
		}
		if err != nil {
			return "", err
		}
	}
	return "", nil
}

// No external effect. The opening, active day, immutable result and audit are
// committed together. Failed preconditions are terminal and never replayed.
func executeRoll(ctx context.Context, tx pgx.Tx, b rollBasis, item rollPlan, user string) (string, error) {
	reason, err := checkRoll(ctx, tx, b, item)
	if err != nil {
		return "", err
	}
	state := "frozen"
	after := gin.H{"day": b.Day, "reviewer": item.Reviewer, "decisionReason": item.DecisionReason}
	if reason == "" {
		closing := b.Closing
		_, err = tx.Exec(ctx, `INSERT INTO manager_roll_openings(day,plan_id,receipt,account_id,equity,available,margin,currency,contract,side,lots,price_ticks,revision)
    VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,'long',$10,$11,$12)`, b.Next, item.ID, closing.Receipt, closing.Account, closing.Equity, closing.Available, closing.Margin, closing.Currency, closing.Contract, closing.Lots, closing.PriceTicks, b.Revision)
		if err != nil {
			return "", err
		}
		result, err := tx.Exec(ctx, `UPDATE manager_roll_state SET day=$2,revision=$3 WHERE market='SIMX' AND day=$1`, b.Day, b.Next, b.Revision)
		if err != nil {
			return "", err
		}
		if result.RowsAffected() != 1 {
			return "", errors.New("SIMX trading day changed")
		}
		state, reason = "done", "已生成独立开账快照"
		after["day"], after["opening"] = b.Next, closing.rollBook
	}
	after["state"], after["outcome"] = state, reason
	_, err = tx.Exec(ctx, `UPDATE manager_roll_plans SET state=$2,reviewer=$3,reviewed_at=coalesce(reviewed_at,clock_timestamp()),decision_reason=$4,
  executor=$5,executed_at=clock_timestamp(),outcome=$6 WHERE id=$1`, item.ID, state, item.Reviewer, item.DecisionReason, user, reason)
	if err != nil {
		return "", err
	}
	return state, audit(ctx, tx, user, "执行交易日切换", "SIMX/"+item.ID, reason, gin.H{"day": b.Day, "state": item.State}, after)
}

// A nonlocking peek avoids touching the statement on every scheduler tick.
// Recheck eligibility after acquiring the same market lock as manual review.
func runRollovers(ctx context.Context, db *pgxpool.Pool) error {
	const due = ` WHERE state='scheduled' AND scheduled_at<=clock_timestamp() ORDER BY scheduled_at,id LIMIT 1`
	var found bool
	if err := db.QueryRow(ctx, "SELECT EXISTS(SELECT 1 FROM manager_roll_plans"+due+")").Scan(&found); err != nil || !found {
		return err
	}
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		basis, err := readRollBasis(ctx, tx, "SIMX", true)
		if err != nil {
			return err
		}
		rows, err := tx.Query(ctx, rollPlans+due+" FOR UPDATE SKIP LOCKED")
		if err != nil {
			return err
		}
		item, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[rollPlan])
		if errors.Is(err, pgx.ErrNoRows) {
			return nil
		}
		if err != nil {
			return err
		}
		_, err = executeRoll(ctx, tx, basis, item, "scheduler/SIMX")
		return err
	})
}
