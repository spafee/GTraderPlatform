package main

import (
	"context"
	"time"

	"github.com/jackc/pgx/v5"
)

// Validity uses absolute instants. An absent bound is open; the upper bound
// is exclusive. A preferred account never grants access by itself.
type traderWindow struct {
	Preferred string     `json:"preferred"`
	From      *time.Time `json:"from"`
	Until     *time.Time `json:"until"`
}

func (w traderWindow) validate(ctx context.Context, tx pgx.Tx, trader string) error {
	for _, bound := range []*time.Time{w.From, w.Until} {
		if bound != nil && (bound.Year() < 2000 || bound.Year() > 2100 || bound.Nanosecond() != 0 || bound.Second() != 0) {
			return mandateError("授权时间必须为整分钟，年份 2000 至 2100")
		}
	}
	if w.From != nil && w.Until != nil && !w.From.Before(*w.Until) {
		return mandateError("授权截止时间必须晚于生效时间")
	}
	if w.Preferred == "" {
		return nil
	}
	if !idPattern.MatchString(w.Preferred) {
		return mandateError("默认子账户编号无效")
	}
	rows, err := tx.Query(ctx, `SELECT a.id FROM manager_accounts a JOIN manager_account_traders t ON t.account_id=a.id
 WHERE t.trader=$1 AND a.id=$2 AND a.parent_id IS NOT NULL AND a.purpose='交易账户' AND a.status IN ('正常','只平仓') FOR SHARE OF a,t`, trader, w.Preferred)
	if err != nil {
		return err
	}
	defer rows.Close()
	if !rows.Next() {
		if rows.Err() != nil {
			return rows.Err()
		}
		return mandateError("默认账户必须是当前交易员已绑定的正常或只平仓交易子账户")
	}
	return nil
}
