package main

import (
	"bufio"
	"bytes"
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed capital.sql
var matchCapitalSQL string

// A separate, operator-invoked process. The API and trading owner have no
// access to this entrypoint. No submit operation exists in the helper.
func inspectRun(parent context.Context, db *pgxpool.Pool) error {
	id, dir, ok := runtimeSource()
	binary, scenario := os.Getenv("MANAGER_INSPECT_BINARY"), os.Getenv("MANAGER_INSPECT_SCENARIO")
	if !ok || filepath.Base(dir) != "telemetry" || !filepath.IsAbs(binary) || !filepath.IsAbs(scenario) {
		return errors.New("inspection requires an absolute simulator path, scenario and named telemetry directory")
	}
	ctx, cancel := context.WithTimeout(parent, 3*time.Minute)
	defer cancel()
	snap, _, err := readRuntimeFile(dir)
	if err != nil || snap["state"] == "running" {
		return errors.New("requires a quiescent independent simulation")
	}
	if err = projectWindow(ctx, db, true); err != nil {
		return err
	}
	cmd := exec.CommandContext(ctx, binary, filepath.Dir(dir), scenario)
	cmd.Env = []string{"LANG=C", "TZ=UTC"}
	stream, err := cmd.StdoutPipe()
	if err != nil {
		return err
	}
	if err = cmd.Start(); err != nil {
		return err
	}
	finished := false
	defer func() {
		if !finished {
			cancel()
			_ = cmd.Wait()
		}
	}()
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		var seq string
		if err := tx.QueryRow(ctx, `SELECT seq::text FROM manager_v2_windows WHERE run=$1 AND part=$2 AND state<>'running' FOR UPDATE`, id, snap["partition"]).Scan(&seq); err != nil || seq != snap["sequence"] {
			return errObservation
		}
		if _, err := tx.Exec(ctx, "CREATE TEMP TABLE checked(line bigint,body jsonb) ON COMMIT DROP"); err != nil {
			return err
		}
		scanner := bufio.NewScanner(stream)
		var end map[string]string
		var totals inspectionTotals
		var line int64
		n, err := tx.CopyFrom(ctx, pgx.Identifier{"checked"}, []string{"line", "body"}, pgx.CopyFromFunc(func() ([]any, error) {
			if !scanner.Scan() {
				return nil, scanner.Err()
			}
			var v map[string]string
			if end != nil || !uniqueRuntimeFields(json.NewDecoder(bytes.NewReader(scanner.Bytes())), 0) || json.Unmarshal(scanner.Bytes(), &v) != nil {
				return nil, errObservation
			}
			if v["kind"] == "end" {
				end = v
				return nil, nil
			}
			if v["tenant"] != "1" || v["partition"] != snap["partition"] || v["revision"] != "11" || v["consumer"] != "18" || v["projection"] != "2" || v["account"] == "" || v["cut"] == "" || !totals.add(v) {
				return nil, errObservation
			}
			line++
			return []any{line, v}, nil
		}))
		if err != nil {
			return err
		}
		if n == 0 || end == nil || scanner.Scan() || scanner.Err() != nil {
			return io.ErrUnexpectedEOF
		}
		finished = true
		if err = cmd.Wait(); err != nil {
			return errors.New("independent history or receipt verification failed")
		}
		summary, err := totals.validate(end)
		if err != nil {
			return err
		}
		var conflict bool
		if err = tx.QueryRow(ctx, `SELECT EXISTS(
   SELECT FROM checked GROUP BY body->>'term',body->>'account'
   HAVING count(*) FILTER (WHERE body->>'kind'='funds')<>1
  ) OR (EXISTS(SELECT FROM manager_v2_checks WHERE run=$1) AND EXISTS(
   SELECT FROM (SELECT line,body,kind FROM manager_v2_proofs WHERE run=$1 AND kind NOT IN ('capital','fifo') AND comparison<>'extra') p
   FULL JOIN checked c USING(line)
   WHERE p.line IS NULL OR c.line IS NULL OR (p.body-'receipt'<>c.body-'receipt' AND NOT (p.kind='effective' AND NOT p.body?'side' AND p.body-'receipt'=c.body-'receipt'-'side')) OR
    (p.body->>'receipt'<>'unknown' AND p.body->>'receipt'<>c.body->>'receipt')))`, id).Scan(&conflict); err != nil {
			return err
		}
		if conflict {
			return errors.New("recorded evidence changed; preserve the original snapshot")
		}
		if tag, err := tx.Exec(ctx, `INSERT INTO manager_v2_checks(run,observed,segments,confirmed,frozen,summary) VALUES($1,$2::text::numeric,$3,$4,$5,NULLIF($6::jsonb,'null'::jsonb))
  ON CONFLICT(run) DO UPDATE SET confirmed=excluded.confirmed,frozen=excluded.frozen,summary=excluded.summary,captured_at=clock_timestamp()
  WHERE manager_v2_checks.observed=excluded.observed AND manager_v2_checks.segments=excluded.segments
  AND (manager_v2_checks.summary IS NULL OR excluded.summary IS NOT NULL)`, id, seq, totals.segments, totals.confirmed, end["frozen"] == "1", summary); err != nil {
			return err
		} else if tag.RowsAffected() != 1 {
			return errObservation
		}
		if _, err = tx.Exec(ctx, `DELETE FROM manager_v2_proofs WHERE run=$1`, id); err != nil {
			return err
		}
		if _, err = tx.Exec(ctx, matchOrdersSQL, id); err != nil {
			return err
		}
		if _, err = tx.Exec(ctx, matchCorrectionsSQL, id); err != nil {
			return err
		}
		if _, err = tx.Exec(ctx, matchCapitalSQL, id); err != nil {
			return err
		}
		return matchFIFO(ctx, tx, id)
	})
}

// Local observer sequence is deliberately absent from the business identity.
// Missing monitoring facts stay visible and never change a confirmed receipt.
const matchOrdersSQL = `
WITH observed AS (
 SELECT body->>'generation' g,body->>'account' a,kind k,body->>'order' o,body->>'event' e,
 count(*) copies,(array_agg(body ORDER BY seq))[1] b
 FROM manager_v2_events WHERE run=$1 AND kind IN ('submit','accepted','fill','cancel_request','cancelled','rejected')
 GROUP BY 1,2,3,4,5
), facts AS (SELECT line,body f,body->>'kind' kind FROM checked)
INSERT INTO manager_v2_proofs
 SELECT $1,coalesce(line,-row_number() OVER (ORDER BY g,a,k,o,e)),(coalesce(f,b)->>'day')::date,coalesce(f->>'account',a),coalesce(kind,k),coalesce(f,jsonb_build_object('kind',k,'day',b->>'day','account',a,'order',o,'event',e,'generation',g,'venue',b->>'venue','instrument',b->>'instrument','execution',b->>'execution','order_lots',b->>'order_lots','limit_ticks',b->>'limit_ticks','ticks',b->>'price_ticks','lots',b->>'lots')),
 CASE WHEN f IS NULL THEN 'extra' WHEN kind IN ('effective','funds','position','order','cost') THEN 'independent'
 WHEN copies IS NULL THEN 'missing' WHEN copies>1 THEN 'duplicate'
 WHEN (b->>'day',b->>'book',b->>'venue',b->>'venue_session',b->>'instrument',b->>'revision',b->>'lots',b->>'order_lots',b->>'limit_ticks',b->>'source_sequence',b->>'execution',b->>'price_ticks',b->>'cancel_request')
 IS DISTINCT FROM (f->>'day',f->>'book',f->>'venue',f->>'session',f->>'instrument',f->>'order_revision',f->>'lots',f->>'order_lots',f->>'limit_ticks',f->>'source_sequence',f->>'execution',f->>'ticks',f->>'cancel_request')
 THEN 'mismatch' ELSE 'matched' END
 FROM facts FULL JOIN observed ON g=f->>'generation' AND a=f->>'account' AND k=kind AND o=f->>'order' AND e=f->>'event'`

// Only the terminal correction appears on a sealed economic line. Compare
// against its exact producer and target, never just the last observed price.
// The book is on the sealed fill. Group by execution identity within this
// single-tenant run and use the fill only when that identity is unique.
const matchCorrectionsSQL = `
WITH corrections AS (
 SELECT body->>'producer' producer,body->>'epoch' epoch,body->>'source_sequence' seq,count(*) copies,(array_agg(body ORDER BY seq))[1] b
 FROM manager_v2_events WHERE run=$1 AND kind='correction' GROUP BY 1,2,3
), fills AS (
 SELECT body->>'venue' venue,body->>'session' venue_session,body->>'execution' execution,
        count(*) originals,any_value(body) original_fill
 FROM checked WHERE body->>'kind'='fill' GROUP BY 1,2,3
), lines AS (
 SELECT line,body f FROM checked WHERE body->>'kind'='effective' AND body?'correction'
), candidates AS MATERIALIZED (
 -- Pair the two streams once, even before the temporary table has statistics.
 -- Unsealed observations have no line and cannot update a proof.
 SELECT line,f,b,copies FROM lines FULL JOIN corrections
 ON producer=f->>'producer' AND epoch=f->>'epoch' AND seq=f->>'source_sequence'
)
UPDATE manager_v2_proofs p SET comparison=CASE
 WHEN b IS NULL THEN 'missing' WHEN copies<>1 OR originals>1 THEN 'duplicate'
 WHEN NULLIF(original_fill->>'book','') IS NULL THEN 'missing'
 WHEN ((original_fill->>'term',original_fill->>'cut',original_fill->>'day',original_fill->>'generation',
        original_fill->>'account',original_fill->>'instrument',original_fill->>'order',original_fill->>'book')
    = (f->>'term',f->>'cut',f->>'day',f->>'generation',f->>'account',f->>'instrument',f->>'order',b->>'book')) IS NOT TRUE THEN 'mismatch'
 WHEN (b->>'day',b->>'generation',b->>'venue',b->>'venue_session',b->>'execution',b->>'correction',b->>'prior',b->>'revision')
 IS DISTINCT FROM (f->>'day',f->>'generation',f->>'venue',f->>'session',f->>'execution',f->>'correction',f->>'prior',f->>'change_revision') THEN 'mismatch'
 WHEN b->>'change'='reverse' THEN CASE WHEN f->>'lots'='0' AND NOT f?'ticks' THEN 'matched' ELSE 'mismatch' END
 WHEN (b->>'account',b->>'instrument',b->>'order',b->>'lots',b->>'price_ticks')
 IS DISTINCT FROM (f->>'account',f->>'instrument',f->>'order',f->>'lots',f->>'ticks') THEN 'mismatch'
 ELSE 'matched' END
 FROM candidates l
 LEFT JOIN fills ON (venue,venue_session,execution)=(f->>'venue',f->>'session',f->>'execution')
 WHERE p.run=$1 AND p.line=l.line`
