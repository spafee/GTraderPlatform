package main

import (
	"context"
	"strconv"

	"github.com/jackc/pgx/v5"
)

type nativeFillStep struct {
	Sequence       string `json:"sequence"`
	Kind           string `json:"kind"`
	Correction     string `json:"correction"`
	Prior          string `json:"prior"`
	Revision       string `json:"revision"`
	Quantity       string `json:"quantity"`
	Price          string `json:"price"`
	Producer       string `json:"producer"`
	Epoch          string `json:"epoch"`
	SourceSequence string `json:"sourceSequence"`
}

// The sealed outcome remains authoritative. Observation gaps must not be
// filled by guessing intermediate prices or by using a different session.
func (r nativeTradeRow) completeTrail() bool {
	if len(r.Trail) == 0 {
		return false
	}
	original := r.Trail[0]
	if original.Kind != "fill" || original.Quantity != r.RawQuantity || original.Price != r.RawPrice {
		return false
	}
	for i := 1; i < len(r.Trail); i++ {
		s := r.Trail[i]
		if s.Prior != strconv.Itoa(i-1) || s.Revision != strconv.Itoa(i) || s.Correction == "" {
			return false
		}
		switch s.Kind {
		case "replace":
			if s.Quantity == "" || s.Price == "" {
				return false
			}
		case "reverse":
			if s.Quantity != "" || s.Price != "" {
				return false
			}
		default:
			return false
		}
	}
	last := r.Trail[len(r.Trail)-1]
	if last.Correction != r.Correction || last.Revision != r.Revision || last.Prior != r.Prior {
		return false
	}
	if last.Kind == "reverse" {
		return r.Status == "reversed" && r.Quantity == "0" && r.Price == ""
	}
	return last.Quantity == r.Quantity && last.Price == r.Price
}

// Batch the page in the same read transaction and cap observations at the
// checked watermark. Reversals carry no account or order of their own.
func loadNativeTrail(ctx context.Context, tx pgx.Tx, run string, items []nativeTradeRow) error {
	if len(items) == 0 {
		return nil
	}
	keys := make([]map[string]string, len(items))
	for i, r := range items {
		keys[i] = map[string]string{"market": r.Market, "session": r.Session, "execution": r.FillID, "generation": r.Generation, "day": r.Day, "account": r.Account, "order": r.OrderID, "contract": r.Contract}
	}
	rows, err := tx.Query(ctx, `WITH targets AS (
 SELECT ordinality::int-1 idx,value k FROM jsonb_array_elements($2::jsonb) WITH ORDINALITY)
 SELECT idx,seq::text,CASE WHEN kind='fill' THEN 'fill' ELSE coalesce(body->>'change','') END,
 coalesce(body->>'correction',''),coalesce(body->>'prior',''),CASE WHEN kind='correction' THEN coalesce(body->>'revision','') ELSE '' END,
 coalesce(body->>'lots',''),coalesce(body->>'price_ticks',''),coalesce(body->>'producer',''),coalesce(body->>'epoch',''),coalesce(body->>'source_sequence','')
 FROM manager_v2_events e JOIN targets ON (body->>'venue',body->>'venue_session',body->>'execution',body->>'generation',body->>'day')=
 (k->>'market',k->>'session',k->>'execution',k->>'generation',replace(k->>'day','-',''))
 AND ((kind='correction' AND body->>'change'='reverse' AND NOT body ?| ARRAY['order','instrument','account'])
 OR (body->>'order',body->>'instrument',body->>'account')=(k->>'order',k->>'contract',k->>'account'))
 WHERE run=$1 AND kind IN ('fill','correction') AND seq<=(SELECT observed FROM manager_v2_checks WHERE run=$1)
 ORDER BY idx,e.seq`, run, keys)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var i int
		var s nativeFillStep
		if err := rows.Scan(&i, &s.Sequence, &s.Kind, &s.Correction, &s.Prior, &s.Revision, &s.Quantity, &s.Price, &s.Producer, &s.Epoch, &s.SourceSequence); err != nil {
			return err
		}
		items[i].Trail = append(items[i].Trail, s)
	}
	if err := rows.Err(); err != nil {
		return err
	}
	for i := range items {
		if !items[i].completeTrail() {
			items[i].TrailGap = true
			items[i].Trail = nil
		}
	}
	return nil
}
