package main

import (
	"context"
	"fmt"
	"maps"
	"math"
	"slices"
	"strings"

	"github.com/jackc/pgx/v5"
)

// Ledger IDs are per member watermarks. Transactions on different
// accounts can commit in a different order from their identity values.
type bookBase struct {
	version, ledger, cash, allocated int64
}
type bookBases map[string]bookBase

const baseConflict bookConflict = "主子资金变化缺少完整划拨依据，请核对原账簿"

func readBookBases(ctx context.Context, tx pgx.Tx, master, currency string, digits int) (bookBases, error) {
	rows, err := tx.Query(ctx, `SELECT a.id,b.version,(b.available-b.allocated)::text,b.allocated::text,
 EXISTS(SELECT FROM manager_fund_requests f WHERE f.account_id=a.id AND f.day=b.day
  AND f.kind='allocation' AND f.currency=b.currency AND f.state='pending'),
 coalesce((SELECT max(l.id) FROM manager_fund_ledger l
 WHERE l.account_id=a.id AND l.currency=b.currency AND l.day=b.day),0)
 FROM manager_accounts a JOIN manager_fund_balances b ON b.account_id=a.id AND b.currency=$2 AND b.day=$3::date
 WHERE (a.id=$1 OR a.parent_id=$1) AND a.purpose='交易账户' AND a.status<>'已销户'`, master, currency, tradeDay)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := bookBases{}
	for rows.Next() {
		var id, cash, allocated string
		var v bookBase
		var pending bool
		if err = rows.Scan(&id, &v.version, &cash, &allocated, &pending, &v.ledger); err != nil {
			return nil, err
		}
		if pending {
			return nil, bookConflict("主子划拨待复核，保留原有交易占用")
		}
		if v.cash, err = minorValue(cash, digits); err != nil {
			return nil, baseConflict
		}
		if v.allocated, err = minorValue(allocated, digits); err != nil {
			return nil, baseConflict
		}
		out[id] = v
	}
	return out, rows.Err()
}

type allocationChange struct {
	id            string
	before, after bookBase
	remaining     int64
}

// Only complete, independently reviewed parent/child transfers may
// advance the pinned bases. No pending hold grants spendable capacity.
func (b *traderBook) allocations(ctx context.Context, tx pgx.Tx, currency string, next bookBases) ([]allocationChange, error) {
	if len(next) != len(b.opening) {
		return nil, baseConflict
	}
	var ids []string
	var marks []int64
	updates := []allocationChange{}
	for id, old := range b.opening {
		now, ok := next[id]
		if !ok {
			return nil, baseConflict
		}
		if old == now {
			continue
		}
		if old.allocated != now.allocated || old.cash < 0 || now.cash < 0 || old.version >= now.version || old.ledger >= now.ledger || len(ids) >= 256 {
			return nil, baseConflict
		}
		prior := old.cash
		if cash, ok := b.check.remaining[id]; ok {
			prior = cash
		}
		remaining, valid := checkedCash(prior, now.cash-old.cash)
		if !valid || remaining < 0 {
			return nil, bookConflict("划拨后的余额不足以覆盖原有交易占用")
		}
		ids = append(ids, id)
		marks = append(marks, old.ledger)
		updates = append(updates, allocationChange{id, old, now, remaining})
	}
	if len(ids) == 0 {
		return nil, nil
	}
	rows, err := tx.Query(ctx, `WITH prior AS(SELECT * FROM unnest($1::text[],$2::bigint[]) AS p(account_id,mark))
 SELECT l.account_id,count(*),sum(l.delta-l.held_delta)::text,
 bool_and(l.kind='allocation' AND r.kind='allocation' AND l.currency=r.currency
 AND l.peer_currency=l.currency AND r.peer_currency=r.currency
 AND r.reviewed_at IS NOT NULL AND r.reviewer<>'' AND r.reviewer<>r.applicant
 AND r.day=l.day AND (r.account_id=$5 OR r.peer_id=$5)
 AND EXISTS(SELECT FROM manager_fund_ledger h WHERE h.request_id=r.id AND h.account_id=r.account_id
    AND h.currency=r.currency AND h.event='hold' AND h.held_delta=r.amount)
 AND ((r.state='approved' AND EXISTS(SELECT FROM manager_fund_ledger debit
    JOIN manager_fund_ledger credit ON credit.request_id=debit.request_id
    WHERE debit.request_id=r.id AND debit.account_id=r.account_id AND credit.account_id=r.peer_id
    AND debit.currency=r.currency AND credit.currency=r.currency AND debit.event='post'
    AND credit.event='post' AND debit.delta=-r.amount AND credit.delta=r.amount))
 OR (r.state='rejected' AND EXISTS(SELECT FROM manager_fund_ledger rel WHERE rel.request_id=r.id
    AND rel.account_id=r.account_id AND rel.currency=r.currency AND rel.event='release' AND rel.held_delta=-r.amount)))
 AND l.peer_id=ANY($6::text[]) AND l.fee_delta=0 AND
 ((l.account_id=r.account_id AND l.peer_id=r.peer_id AND
    ((l.event='hold' AND l.held_delta=r.amount AND r.state IN ('approved','rejected'))
     OR (l.event='release' AND l.held_delta=-r.amount AND r.state='rejected')
     OR (l.event='post' AND l.delta=-r.amount AND r.state='approved')))
 OR (l.account_id=r.peer_id AND l.peer_id=r.account_id AND l.event='post' AND
     l.delta=r.amount AND r.state='approved')))
 FROM prior p JOIN manager_fund_ledger l ON l.account_id=p.account_id AND l.id>p.mark
 JOIN manager_fund_requests r ON r.id=l.request_id
 WHERE l.currency=$3 AND l.day=$4::date GROUP BY l.account_id`, ids, marks, currency, tradeDay, b.master, slices.Collect(maps.Keys(next)))
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	count := 0
	var credits, debits int64
	for rows.Next() {
		var id, raw string
		var n int64
		var valid bool
		if err = rows.Scan(&id, &n, &raw, &valid); err != nil {
			return nil, err
		}
		delta, e := minorValue(raw, b.digits)
		old, now := b.opening[id], next[id]
		if e != nil || !valid || n != now.version-old.version || delta != now.cash-old.cash {
			return nil, baseConflict
		}
		if delta > 0 {
			if credits > math.MaxInt64-delta {
				return nil, baseConflict
			}
			credits += delta
		} else {
			if debits > math.MaxInt64+delta {
				return nil, baseConflict
			}
			debits -= delta
		}
		count++
	}
	if err = rows.Err(); err != nil {
		return nil, err
	}
	if count != len(ids) || credits != debits {
		return nil, baseConflict
	}
	return updates, nil
}

func (b *traderBook) reallocate(updates []allocationChange) error {
	if len(updates) == 0 {
		return nil
	}
	if b.frozen || b.process == nil {
		return errFamilyReceipt
	}
	for _, u := range updates {
		if b.ids[u.id] == 0 {
			b.ids[u.id] = len(b.ids) + 1
		}
	}
	slices.SortFunc(updates, func(x, y allocationChange) int { return b.ids[x.id] - b.ids[y.id] })
	var input, expected strings.Builder
	fmt.Fprintln(&input, b.ids[b.master], -2, len(updates))
	for _, u := range updates {
		fmt.Fprintln(&input, b.ids[u.id], u.before.version, u.before.cash, u.after.version, u.after.cash)
		fmt.Fprintln(&expected, "fund", b.ids[u.id], u.after.version, u.after.cash, u.remaining, b.check.family)
	}
	out, err := b.exchange(input.String(), len(updates))
	if err != nil || out.String() != expected.String() || b.verifyCut(out.cut) != nil {
		return errFamilyReceipt
	}
	for _, u := range updates {
		b.opening[u.id] = u.after
		b.check.remaining[u.id] = u.remaining
	}
	return nil
}
