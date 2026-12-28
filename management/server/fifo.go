package main

import (
	"context"
	"math/big"
	"strconv"

	"github.com/jackc/pgx/v5"
)

// Signed, local to one sealed segment. A segment does not certify a
// prior-day position, mark, currency conversion or cash entitlement.
type fifoFill struct{ qty, price int64 }
type segmentFIFO struct {
	layers              []fifoFill
	net, closed, spread big.Int
}

func (s *segmentFIFO) apply(side string, qty, ticks int64) error {
	if qty < 0 || ticks < 0 || (qty == 0) != (ticks == 0) || (side != "buy" && side != "sell") {
		return errObservation
	}
	if side == "sell" {
		qty = -qty
	}
	s.net.Add(&s.net, big.NewInt(qty))
	for qty != 0 && len(s.layers) > 0 && (s.layers[0].qty > 0) != (qty > 0) {
		front := &s.layers[0]
		n := min(max(qty, -qty), max(front.qty, -front.qty))
		s.closed.Add(&s.closed, big.NewInt(n))
		if front.qty < 0 {
			n = -n
		}
		s.spread.Add(&s.spread, new(big.Int).Mul(big.NewInt(n), big.NewInt(ticks-front.price)))
		qty += n
		front.qty -= n
		if front.qty == 0 {
			s.layers = s.layers[1:]
		}
	}
	if qty != 0 {
		s.layers = append(s.layers, fifoFill{qty, ticks})
	}
	return nil
}

func matchFIFO(ctx context.Context, tx pgx.Tx, id string) error {
	rows, err := tx.Query(ctx, `SELECT body FROM checked WHERE body->>'kind' IN ('position','effective') ORDER BY line`)
	if err != nil {
		return err
	}
	defer rows.Close()
	type key [7]string
	byKey := map[key]*segmentFIFO{}
	var summaries []map[string]string
	for rows.Next() {
		var v map[string]string
		if err = rows.Scan(&v); err != nil {
			return err
		}
		k := key{v["term"], v["generation"], v["cut"], v["day"], v["account"], v["venue"], v["instrument"]}
		if v["kind"] == "position" {
			if byKey[k] != nil {
				return errObservation
			}
			byKey[k] = &segmentFIFO{}
			summaries = append(summaries, v)
			continue
		}
		s := byKey[k]
		lots, e := strconv.ParseInt(v["lots"], 10, 64)
		if e != nil || s == nil {
			return errObservation
		}
		var ticks int64
		if raw, ok := v["ticks"]; ok {
			ticks, e = strconv.ParseInt(raw, 10, 64)
			if e != nil || ticks <= 0 {
				return errObservation
			}
		}
		if err = s.apply(v["side"], lots, ticks); err != nil {
			return err
		}
	}
	if err = rows.Err(); err != nil {
		return err
	}
	if _, err = tx.Exec(ctx, "CREATE TEMP TABLE fifo(line bigint, body jsonb) ON COMMIT DROP"); err != nil {
		return err
	}
	_, err = tx.CopyFrom(ctx, pgx.Identifier{"fifo"}, []string{"line", "body"}, pgx.CopyFromSlice(len(summaries), func(i int) ([]any, error) {
		v := summaries[i]
		s := byKey[key{v["term"], v["generation"], v["cut"], v["day"], v["account"], v["venue"], v["instrument"]}]
		v["kind"], v["net_lots"], v["closed"], v["spread"] = "fifo", s.net.String(), s.closed.String(), s.spread.String()
		var basis big.Int
		for _, l := range s.layers {
			basis.Add(&basis, new(big.Int).Mul(big.NewInt(l.qty), big.NewInt(l.price)))
		}
		v["signed_basis"] = basis.String()
		return []any{int64(i + 1), v}, nil
	}))
	if err != nil {
		return err
	}
	_, err = tx.Exec(ctx, `INSERT INTO manager_v2_proofs
 SELECT $1,(SELECT max(line) FROM manager_v2_proofs WHERE run=$1)+line,
 (body->>'day')::date,body->>'account','fifo',body,
 CASE WHEN body->>'receipt'<>'confirmed' THEN 'unknown'
 WHEN body->>'net_lots'=body->>'lots' THEN 'matched' ELSE 'mismatch' END FROM fifo`, id)
	return err
}
