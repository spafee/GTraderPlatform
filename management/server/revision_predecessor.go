package main

import (
	"context"
	"errors"

	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/marketwire"
)

// The preceding day is an anchor, never part of the proposed correction.
// Read the nearest registered day, even when unpublished. Skipping an
// unresolved day to reach an older published balance would hide a gap.
const predecessorSQL = `WITH prev AS (
 SELECT run,market,day,following FROM manager_daily_terms
 WHERE market=$1 AND day<$2::date ORDER BY day DESC LIMIT 1
)
SELECT t.day::text,t.following::text,coalesce(d.published,false),
 coalesce(d.card,'{}'),coalesce(d.statement,'{}'),coalesce(d.evidence,''),coalesce(d.version,0),
 coalesce(i.response,'{}'),coalesce(CASE WHEN d.version=1 THEN pub.response ELSE rr.response END,'{}'),
 coalesce(rp.payload->'Days','[]'),coalesce(old.card#>>'{Terms,Version}','')
 FROM prev t LEFT JOIN manager_effective_days d ON d.run=t.run
 LEFT JOIN manager_market_intents i ON i.run=t.run AND i.step='settle' AND i.response->>'Nonce'=i.nonce::text
 LEFT JOIN manager_daily_closings c ON c.run=t.run
 LEFT JOIN manager_market_intents pub ON pub.run=t.run AND pub.step='publish'
 AND pub.nonce=c.receipt AND pub.response->>'Nonce'=pub.nonce::text
 LEFT JOIN manager_revision_entries e ON e.run=t.run AND e.version=d.version
 LEFT JOIN manager_revision_entries old ON old.run=t.run AND old.version=d.version-1
 LEFT JOIN manager_revision_receipts rr ON rr.job=e.job AND rr.market=t.market
 LEFT JOIN manager_revision_intents ri ON ri.job=rr.job AND ri.nonce=rr.nonce AND rr.response @> ri.command
 LEFT JOIN manager_revision_plans rp ON rp.job=ri.job`

func verifyRevisionOpening(ctx context.Context, tx pgx.Tx, market string, head revisionSource) error {
	var prev revisionSource
	var version int64
	var original, posted marketwire.Receipt
	var days []marketwire.RevisionDay
	var evidence, priorRate string
	c := &prev.Current
	err := tx.QueryRow(ctx, predecessorSQL, market, head.Current.Day).Scan(&c.Day, &prev.Next, &c.Published,
		&prev.Card, &c.Statement, &evidence, &version, &original, &posted, &days, &priorRate)
	if errors.Is(err, pgx.ErrNoRows) {
		if head.Bill.Segments != 1 {
			return dailyError("重算起始日前缺少已上场的结算单")
		}
		return nil
	}
	if err != nil {
		return err
	}
	t := prev.Card.Terms
	if !c.Published || !intactRevisionCard(prev.Card) || t.Day != c.Day ||
		original.Market != market || original.Day != c.Day || original.Next != prev.Next ||
		original.Action != "settle" || !original.Confirms(original.Key) ||
		!original.Current.SameInstrument(t) || original.Current.FillTicks != t.FillTicks ||
		posted.Market != market || !posted.Confirms(posted.Key) {
		return dailyError("重算起始日前的结算或上场回执不完整")
	}
	rec := marketwire.Receipt{Key: marketwire.Key{Current: t}, Generation: original.Generation, Evidence: evidence}
	bill, ok := rec.Settlement()
	if !ok || verifyRevisionFills(original, bill) != nil {
		return dailyError("前一交易日的有效结算与原始成交不符")
	}
	if version == 1 {
		if original.Current != t || posted.Action != "publish" || posted.Day != c.Day || posted.Current != t ||
			posted.Next != prev.Next || posted.Evidence != evidence {
			return dailyError("前一交易日的原始上场依据不匹配")
		}
	} else {
		// A single revision receipt can cover multiple days. Its last day
		// need not be the predecessor we are validating.
		if version == 2 {
			priorRate = original.Current.Version
		}
		if !includesRevisionDay(posted.Key, days, priorRate, t, bill) {
			return dailyError("前一交易日的更正上场依据不匹配")
		}
	}
	checked, err := reconcileDaily(prev.Card, bill)
	prev.Bill = bill
	if err != nil || checked != c.Statement || !followsClosing(prev, head) {
		return dailyError("重算起始日的期初资金、昨仓、结算价或成交段与前一交易日不符")
	}
	return nil
}

func includesRevisionDay(key marketwire.Key, days []marketwire.RevisionDay, priorRate string, terms marketwire.Terms, bill marketwire.Settlement) bool {
	if priorRate == "" || key.Action != "revise" || len(days) == 0 || len(days) > marketwire.MaxRevisionDays || marketwire.ChainID(days) != key.Chain {
		return false
	}
	for _, d := range days {
		if d.Terms.Day == terms.Day {
			return d.Terms == terms && d.Bill == bill && d.PreviousVersion == priorRate
		}
	}
	return false
}

func followsClosing(prev, next revisionSource) bool {
	a, b := prev.Bill, next.Bill
	return prev.Current.Published && prev.Next == next.Current.Day && b.Segments == 2 &&
		prev.Card.Terms.SameInstrument(next.Card.Terms) && prev.Card.Snapshot.rateContract == next.Card.Snapshot.rateContract &&
		b.First > 0 && b.First-1 == a.Through && b.Opening == a.Balance && b.PriorLots == a.Position && b.PriorTicks == a.MarkTicks
}
