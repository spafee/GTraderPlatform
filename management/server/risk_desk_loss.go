package main

import (
	"context"
	"maps"
	"slices"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// Confirmed P&L excludes transfers, order reservations and unmarked prices.
func (p fundPicture) confirmedNet(account string) (int64, bool) {
	select {
	case <-p.done:
		return 0, false
	default:
	}
	u := p.usage[account]
	if p.frozen || u.invalid || u.fee < 0 {
		return 0, false
	}
	return checkedCash(u.realized, u.marked, -u.fee)
}

// Admission holds desk.mu. Prior fills and marks have already published.
// No prior book means this owner has not processed a trade for the account.
func (d *traderDesk) lossReason(account, master, currency string, digits int, threshold string) string {
	const unknown = "亏损依据不可核验，暂停开仓"
	limit, e := minorValue(threshold, digits)
	if e != nil || limit <= 0 || d == nil {
		return unknown
	}
	key := [2]string{master, currency}
	b := d.books[key]
	if b == nil {
		if d.assigned[[2]string{account, currency}] != "" {
			return unknown
		}
		return ""
	}
	if b.stopped() {
		return unknown
	}
	if s := d.published.Load(); s != nil {
		for _, p := range s.funds {
			if p.master != master || p.currency != currency {
				continue
			}
			if _, ok := p.bases[account]; !ok || p.digits != digits {
				return unknown
			}
			net, valid := p.confirmedNet(account)
			if !valid {
				return unknown
			}
			if net <= -limit {
				return "已确认净损益 " + minorDisplay(net, digits) + " " + currency + "，触及亏损限额 " + threshold + "，仅可平仓"
			}
			return ""
		}
	}
	return unknown
}

// The read-only view compares the owner's pinned net with limits active at
// query time. Multiple independently approved restrictions may overlap.
func (p fundPicture) showLoss(ctx context.Context, tx pgx.Tx, members []gin.H) error {
	rows, err := tx.Query(ctx, `SELECT DISTINCT ON(t.account_id) t.account_id,t.command::text,t.loss_threshold
 FROM manager_desk_risk_targets t
 WHERE t.day=$1::date AND t.currency=$2 AND t.account_id=ANY($3::text[]) AND t.action='deskLoss'
 AND NOT EXISTS(SELECT FROM manager_desk_risk_targets u WHERE u.restores=t.command AND u.account_id=t.account_id)
 ORDER BY t.account_id,t.loss_threshold::numeric,t.command`, tradeDay, p.currency, slices.Collect(maps.Keys(p.bases)))
	if err != nil {
		return err
	}
	defer rows.Close()
	type rule struct{ id, limit string }
	rules := map[string]rule{}
	for rows.Next() {
		var account string
		var r rule
		if err := rows.Scan(&account, &r.id, &r.limit); err != nil {
			return err
		}
		rules[account] = r
	}
	if err := rows.Err(); err != nil {
		return err
	}
	for _, m := range members {
		account := m["account"].(string)
		net, ok := p.confirmedNet(account)
		if ok && m["remaining"] != nil {
			m["confirmedNet"] = minorDisplay(net, p.digits)
		}
		r, exists := rules[account]
		if !exists {
			continue
		}
		m["lossCase"], m["lossLimit"] = r.id, r.limit
		limit, e := minorValue(r.limit, p.digits)
		if e != nil || limit <= 0 || !ok {
			m["lossWarning"] = "亏损依据待核对"
			continue
		}
		if net <= -limit {
			m["lossReached"] = true
			m["lossWarning"] = "触及亏损限额，仅可平仓"
		}
	}
	return nil
}
