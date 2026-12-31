package main

import (
	"context"
	"fmt"
	"math/big"

	"github.com/jackc/pgx/v5"
)

// A reconciliation certifies one account book, not an exchange allocation.
// Only accept that evidence while its exact cutoff, binding and versions
// still match. Read only direct, same-day settlement FX into CNY.
const trialBookSQL = `WITH books AS (
 SELECT b.*,max(updated_at) OVER(PARTITION BY account_id) AS cut
 FROM manager_fund_balances b WHERE b.day=$1 AND b.account_id=ANY($2::text[])
)
SELECT b.account_id,b.currency,b.balance::text,b.equity::text,b.available::text,
 b.margin::text,b.held::text,b.fee::text,b.pnl::text,
 to_char(b.updated_at AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"'),
 coalesce(fx.rate::text,''),coalesce(fx.version::text,''),u.digits IS NOT NULL AND u.rounding IS NOT NULL,
 concat_ws('/',b.account_id,b.currency,b.version,u.version,base.version,rec.id,rec.version),
 CASE WHEN EXISTS (SELECT FROM manager_fund_balances other WHERE other.account_id=b.account_id AND other.day<>b.day)
  THEN '不同币种资金簿业务日不一致'
  WHEN rec.id IS NULL THEN '缺少资金对账'
  WHEN rec.cutoff<>b.cut OR rec.snapshot#>>'{book,version}' IS DISTINCT FROM a.version::text
    OR CASE WHEN rec.snapshot#>'{book,statements}' IS NOT NULL THEN
     (rec.snapshot#>'{book,statements}') IS DISTINCT FROM
       (SELECT jsonb_agg(sc.id::text ORDER BY sc.id) FROM manager_counter_current sc WHERE sc.account_id=a.id AND sc.day=b.day)
     OR jsonb_array_length(rec.snapshot#>'{book,statements}')<>(SELECT count(*) FROM manager_counter_members WHERE id=a.id)
    ELSE EXISTS(SELECT FROM manager_counter_members WHERE id=a.id)
    OR (SELECT count(*) FROM manager_account_counters c WHERE c.account_id=a.id)<>1
    OR NOT EXISTS(SELECT FROM manager_account_counters c WHERE c.account_id=a.id AND c.counter=rec.counter AND c.external=rec.external)
    OR EXISTS(SELECT FROM manager_account_counters c WHERE c.account_id<>a.id AND c.counter=rec.counter AND c.external=rec.external) END
    OR NOT EXISTS(SELECT FROM jsonb_array_elements(rec.snapshot#>'{book,items}') q
       WHERE q->>'currency'=b.currency AND q->>'version'=b.version::text AND q->>'rateVersion' IS NOT DISTINCT FROM fx.version::text)
  THEN '资金对账截止、版本或绑定已变化'
  WHEN rec.issues>0 THEN '资金对账存在差异'
  WHEN rec.state='verified' THEN '已核对'
  ELSE '资金对账未确认' END
FROM books b JOIN manager_accounts a ON a.id=b.account_id
 JOIN manager_ops_currency u ON u.code=b.currency
 LEFT JOIN manager_ops_currency base ON base.code='CNY'
 LEFT JOIN manager_ops_fx fx ON fx.base=b.currency AND fx.quote='CNY' AND fx.basis='settlement' AND fx.day=b.day
 LEFT JOIN LATERAL (
  SELECT r.id,r.cutoff,r.snapshot,r.issues,r.counter,r.external,e.state,e.version
  FROM manager_reconcile r JOIN manager_reconcile_events e ON e.reconcile_id=r.id
  WHERE r.account_id=b.account_id AND r.day=b.day
  ORDER BY r.id DESC,e.version DESC LIMIT 1
 ) rec ON true
ORDER BY b.account_id,b.currency`

func (r *trialRun) books(ctx context.Context, tx pgx.Tx) error {
	start := len(r.Issues)
	rows, err := tx.Query(ctx, trialBookSQL, r.Day, r.members)
	if err != nil {
		return err
	}
	defer rows.Close()
	seen := make(map[string]bool)
	for rows.Next() {
		var b trialBook
		var fxVersion, revision string
		var complete bool
		if err := rows.Scan(&b.Account, &b.Currency, &b.Balance, &b.Equity, &b.Available, &b.Margin, &b.Held, &b.Fee, &b.PnL,
			&b.UpdatedAt, &b.FXRate, &fxVersion, &complete, &revision, &b.Reconcile); err != nil {
			return err
		}
		seen[b.Account] = true
		r.revisions = append(r.revisions, "book/"+revision)
		if b.Currency == "CNY" {
			b.FXRate = "1"
			b.FXSource = "本币"
		} else if b.FXRate != "" {
			b.FXSource = "结算汇率版本 " + fxVersion
		} else {
			r.issue(b.Account, "", "fx", "缺少当日 "+b.Currency+" 至 CNY 的结算汇率")
		}
		if !complete {
			r.issue(b.Account, "", "currency", b.Currency+" 币种精度或取整规则缺失")
		}
		if b.FXRate != "" && complete && r.rounding != "" {
			b.BaseEquity, err = moneyText(new(big.Rat).Mul(rateNumber(b.Equity), rateNumber(b.FXRate)), r.digits, r.rounding)
			if err != nil {
				return err
			}
		}
		if b.Reconcile != "已核对" {
			r.issue(b.Account, "", "book", b.Currency+" "+b.Reconcile)
		}
		if rateNumber(b.Held).Sign() != 0 {
			r.issue(b.Account, "", "hold", b.Currency+" 仍有资金申请占用 "+b.Held)
		}
		r.Books = append(r.Books, b)
	}
	if err := rows.Err(); err != nil {
		return err
	}
	for _, id := range r.members {
		if !seen[id] {
			r.issue(id, "", "book", "缺少该业务日的账户资金簿")
		}
	}
	// A request for a deposit can remain pending without any hold.
	rows, err = tx.Query(ctx, `SELECT a.id,string_agg(f.id::text,',' ORDER BY f.id)
    FROM manager_accounts a JOIN manager_fund_requests f ON a.id=f.account_id OR a.id=f.peer_id
    WHERE a.id=ANY($2::text[]) AND f.day=$1 AND f.state='pending' GROUP BY a.id ORDER BY a.id`, r.Day, r.members)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var account, ids string
		if err := rows.Scan(&account, &ids); err != nil {
			return err
		}
		r.revisions = append(r.revisions, "pending/"+account+"/"+ids)
		r.issue(account, "", "funds", "存在待复核资金申请")
	}
	if err := rows.Err(); err != nil {
		return err
	}
	r.check("资金簿、资金对账与结算汇率", fmt.Sprintf("共 %d 项整户分币种账面，非单一交易所分账，不与局部样本相减", len(r.Books)), start)
	return nil
}
