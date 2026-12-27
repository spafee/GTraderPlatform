package main

import (
	"context"
	_ "embed"
	"errors"
	"strconv"

	"github.com/jackc/pgx/v5"
	"gtrader/manager/bridge"
)

//go:embed release.sql
var releaseSchema string
var errRelease = errors.New("来源、核账、审批或消费状态不满足要求，保留冻结并核对原记录")

// Only this one-order C++ simulation has a certified complete projection.
// Its USD amounts are integer cents. A tick is $0.01 and the multiplier is
// 100. The simulated counter charges a flat two cents per executed lot.
// No management account's CNY balance or configured rate is substituted.
type releaseAmounts struct {
	Opening   string `json:"opening"`
	Available string `json:"available"`
	Margin    string `json:"margin"`
	Fee       string `json:"fee"`
	Equity    string `json:"equity"`
	Turnover  string `json:"turnover"`
}

func releaseMoney(x uint64) string {
	return strconv.FormatUint(x/100, 10) + "." + strconv.FormatUint(x%100+100, 10)[1:]
}
func amountsFor(s *bridge.Snapshot) releaseAmounts {
	equity := s.Opening - s.Fee
	return releaseAmounts{releaseMoney(s.Opening), releaseMoney(equity - s.Margin), releaseMoney(s.Margin), releaseMoney(s.Fee), releaseMoney(equity), releaseMoney(s.Price * s.Lots * 100)}
}

// Projection completeness is checked against the original prepare_current
// source as well as the reporting views, never inferred from a row count alone.
func matchesProjection(ctx context.Context, tx pgx.Tx, day string, s *bridge.Snapshot) (bool, error) {
	f, err := platformTrade(day, s)
	if err != nil {
		return false, nil
	}
	var ok bool
	err = tx.QueryRow(ctx, `WITH scope AS (
 SELECT * FROM manager_trade_cuts WHERE day=$1 AND source='platform'
 ), orders AS (SELECT * FROM manager_trade_order_facts WHERE day=$1 AND source='platform'),
 fills AS (SELECT * FROM manager_trade_fill_facts WHERE day=$1 AND source='platform')
 SELECT (SELECT count(*)=1 FROM scope) AND
 EXISTS (SELECT FROM scope WHERE account_id=$2 AND cutoff=$3 AND as_of=$4::text::timestamptz)
 AND (SELECT count(*)=1 FROM manager_trade_frames WHERE day=$1)
 AND EXISTS (SELECT FROM manager_trade_frames WHERE day=$1 AND account_id=$2 AND cutoff=$3 AND frame_id=$5 AND payload=$6::jsonb)
 AND (SELECT count(*)=1 FROM orders) AND (SELECT count(*)=1 FROM fills)
 AND EXISTS(SELECT FROM orders o JOIN fills f USING(source,day,account_id,order_id)
 WHERE o.account_id=$2 AND o.at=$4::text::timestamptz AND f.at=o.at AND o.order_id=$7 AND f.fill_id=$8
 AND o.market='SIMX' AND o.product='DEMO' AND o.contract='DEMO99' AND o.strategy='MEMSIM' AND o.venue='platform'
 AND o.side='买开' AND o.status='filled' AND o.price=99 AND o.quantity=1 AND o.canceled=0 AND f.price=o.price AND f.quantity=o.quantity)
 AND NOT EXISTS(SELECT FROM manager_trade_adjustments WHERE day=$1 AND source='platform')
 AND NOT EXISTS(SELECT FROM manager_trade_counter_facts WHERE day=$1 AND source='platform')`, day, f.Account, f.Cutoff, f.At, f.ID, f, f.Order, f.Fill).Scan(&ok)
	return ok, err
}

// A date rollover uses the retained proof, original request, full confirmed
// image and domestic projection in the same transaction. Never contact the
// counter from a read, start a new delivery or infer success from a file.
func verifiedStatement(ctx context.Context, tx pgx.Tx, day string) (bool, error) {
	var prepared, current *bridge.Snapshot
	err := tx.QueryRow(ctx, `SELECT r.evidence,p.evidence FROM manager_platform p
 JOIN manager_release_requests r USING(day) JOIN manager_release_statements t USING(day)
 WHERE p.day=$1 AND p.state='confirmed' AND r.state='confirmed' AND r.reviewer<>'' AND r.submitted_by<>''
 AND t.body=p.evidence AND t.generation=(p.evidence->>'generation')::bigint AND t.cutoff=(p.evidence->>'cutoff')::bigint
 AND t.receipt=p.evidence->>'receipt' AND t.revision=11 AND t.currency='USD' AND t.contract='DEMO99' AND t.lots=1 AND t.price_ticks=99
 AND t.opening=100000000 AND t.fee=2 AND t.margin=100 AND t.available=99999898 AND t.equity=99999998`, day).Scan(&prepared, &current)
	if errors.Is(err, pgx.ErrNoRows) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	if bridge.Check(prepared, day) != nil || bridge.Check(current, day) != nil || prepared.State != "prepared" || current.State != "confirmed" || !samePlatformProof(prepared, current) {
		return false, nil
	}
	return matchesProjection(ctx, tx, day, current)
}
