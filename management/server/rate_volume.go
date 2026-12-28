package main

import (
	"context"
	"errors"
	"strconv"

	"github.com/jackc/pgx/v5"
)

type trialFeeVolume struct {
	account, contract string
	today             int
	invalid           bool
	snapshot          rateSnapshot
	priorMonth        *int
}

// Before the current trading day, every day of the month must be accounted
// for. Open days require a complete cutoff. Closed days cannot contain
// effective fills. Never bridge missing days with zero or another market.
const priorRateVolumeSQL = `
WITH days AS (
 SELECT $1::text::date-i AS day FROM generate_series(1,extract(day FROM $1::text::date)::int-1) AS s(i)
), history AS (
 SELECT f.day,sum(f.quantity) AS lots,
        bool_and(coalesce(f.market=$3 AND f.currency=$5 AND f.multiplier=$6,false)) AS aligned
 FROM manager_trade_fills f JOIN days d USING(day)
 WHERE f.source='simulation' AND f.account_id=$2 AND f.contract=$4 AND f.quantity>0
 GROUP BY f.day
)
SELECT coalesce(bool_and(CASE WHEN e.state='closed' THEN h.lots IS NULL
                             WHEN e.state='open' THEN coalesce(c.complete,false) AND coalesce(h.aligned,true)
                             ELSE false END),true),
       coalesce(sum(h.lots),0)::text,
       coalesce(string_agg(concat_ws('/',d.day,e.state,e.version,c.cutoff,c.complete,h.lots,h.aligned),',' ORDER BY d.day),'')
FROM days d
LEFT JOIN manager_ops_calendar e ON e.market=$3 AND e.day=d.day
LEFT JOIN manager_trade_cuts c ON c.account_id=$2 AND c.source='simulation' AND c.day=d.day
LEFT JOIN history h ON h.day=d.day`

func (r *trialRun) quoteFill(ctx context.Context, tx pgx.Tx, v *trialFeeVolume, in rateTrial, prior int) (rateResult, error) {
	if v.snapshot.Account == "" {
		s, err := loadRateSnapshot(ctx, tx, in.Account, in.Contract, in.Day)
		if errors.Is(err, errCurrencyRule) {
			return rateResult{}, rateBad(err.Error())
		}
		if err != nil {
			return rateResult{}, err
		}
		v.snapshot = s
		for _, candidate := range s.Rules {
			if candidate.Rule.TierBasis != "month" {
				continue
			}
			var covered bool
			var lots, revision string
			err = tx.QueryRow(ctx, priorRateVolumeSQL, in.Day, in.Account, s.Market, in.Contract, s.Currency, s.Multiplier).Scan(&covered, &lots, &revision)
			if err != nil {
				return rateResult{}, err
			}
			r.revisions = append(r.revisions, "volume/"+in.Account+"/"+in.Contract+"/"+revision)
			if n, e := strconv.Atoi(lots); covered && e == nil && n >= 0 && int64(n) <= maxRateVolume {
				v.priorMonth = &n
			}
			break
		}
	}
	if !v.invalid {
		in.PriorDayLots = &prior
		if v.priorMonth != nil {
			n := *v.priorMonth + prior
			in.PriorMonthLots = &n
		}
	}
	return v.snapshot.quote(in)
}
