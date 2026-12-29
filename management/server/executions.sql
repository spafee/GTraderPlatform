-- Within one tenant and run, each fill must have one effective line.
-- Only use any_value for a unique row. Totals cannot detect a substitution.
-- The sealed fill proves the book and original quantity/price. The sealed
-- effective line proves the side and latest revision, including reversals.
WITH sealed AS (
 SELECT body->>'venue' venue,body->>'session' session_id,body->>'execution' execution,
   count(*) FILTER (WHERE body->>'kind'='fill') originals,
   count(*) FILTER (WHERE body->>'kind'='effective') effects,
   any_value(body) FILTER (WHERE body->>'kind'='fill') original_fill,
   any_value(body->>'side') FILTER (WHERE body->>'kind'='effective') side
 FROM checked WHERE body->>'kind' IN ('fill','effective') GROUP BY 1,2,3
), observations AS (
 SELECT body->>'venue' venue,body->>'venue_session' session_id,body->>'execution' execution,
   count(*) FILTER (WHERE kind='fill') fills,
   any_value(body->>'side') FILTER (WHERE kind='fill') observed_side,
   count(*) FILTER (WHERE kind='correction') changes,
   count(DISTINCT body->>'prior') FILTER (WHERE kind='correction') predecessors,
   bool_and((body->>'revision')::numeric=(body->>'prior')::numeric+1) FILTER (WHERE kind='correction') valid_steps,
   max((body->>'revision')::numeric) FILTER (WHERE kind='correction') last_revision
 FROM manager_v2_events WHERE run=$1 AND kind IN ('fill','correction') GROUP BY 1,2,3
), corrections AS (
 SELECT body->>'producer' producer,body->>'epoch' epoch,body->>'source_sequence' seq,
        count(*) copies,any_value(body) b
 FROM manager_v2_events WHERE run=$1 AND kind='correction' GROUP BY 1,2,3
), lines AS (
 SELECT line,body f FROM checked WHERE body->>'kind' IN ('fill','effective')
), candidates AS MATERIALIZED (
 -- Pair the two streams once, before the temporary table has statistics.
 -- A rolling observation must never create or overwrite a sealed line.
 SELECT line,f,b,copies FROM lines LEFT JOIN corrections
 ON f->>'kind'='effective' AND producer=f->>'producer' AND epoch=f->>'epoch' AND seq=f->>'source_sequence'
), outcomes AS (
 SELECT line,CASE
 WHEN originals>1 OR effects>1 THEN 'duplicate'
 WHEN original_fill IS NULL OR effects=0 THEN 'missing'
 WHEN f->>'kind'='fill' THEN CASE
   WHEN fills>1 THEN 'duplicate'
   WHEN side IS NULL OR observed_side IS NULL THEN 'missing'
   WHEN side<>observed_side THEN 'mismatch' ELSE 'matched' END
 WHEN NULLIF(original_fill->>'book','') IS NULL OR NULLIF(f->>'original','') IS NULL
   OR NULLIF(f->>'original_ticks','') IS NULL THEN 'missing'
 WHEN ((original_fill->>'term',original_fill->>'cut',original_fill->>'day',original_fill->>'generation',
        original_fill->>'account',original_fill->>'instrument',original_fill->>'order',original_fill->>'lots',original_fill->>'ticks')
    = (f->>'term',f->>'cut',f->>'day',f->>'generation',f->>'account',f->>'instrument',f->>'order',f->>'original',f->>'original_ticks')) IS NOT TRUE THEN 'mismatch'
 WHEN NOT (f?'correction') THEN CASE
   WHEN changes>0 OR f ?| ARRAY['producer','epoch','source_sequence','prior','change_revision']
     OR (f->>'lots',f->>'ticks') IS DISTINCT FROM (f->>'original',f->>'original_ticks') THEN 'mismatch'
   ELSE 'independent' END
 WHEN b IS NULL THEN 'missing'
 WHEN copies<>1 OR changes<>predecessors THEN 'duplicate'
 WHEN valid_steps IS NOT TRUE OR original_fill->>'book' IS DISTINCT FROM b->>'book' OR last_revision::text IS DISTINCT FROM f->>'change_revision' THEN 'mismatch'
 WHEN (b->>'day',b->>'generation',b->>'venue',b->>'venue_session',b->>'execution',b->>'correction',b->>'prior',b->>'revision')
 IS DISTINCT FROM (f->>'day',f->>'generation',f->>'venue',f->>'session',f->>'execution',f->>'correction',f->>'prior',f->>'change_revision') THEN 'mismatch'
 WHEN b->>'change'='reverse' THEN CASE WHEN f->>'lots'='0' AND NOT (f?'ticks') THEN 'matched' ELSE 'mismatch' END
 WHEN b->>'change' IS DISTINCT FROM 'replace' OR (b->>'account',b->>'instrument',b->>'order',b->>'lots',b->>'price_ticks')
 IS DISTINCT FROM (f->>'account',f->>'instrument',f->>'order',f->>'lots',f->>'ticks') THEN 'mismatch'
 ELSE 'matched' END result
 FROM candidates
 LEFT JOIN sealed ON (venue,session_id,execution)=(f->>'venue',f->>'session',f->>'execution')
 LEFT JOIN observations USING (venue,session_id,execution)
)
UPDATE manager_v2_proofs p SET comparison=o.result FROM outcomes o
 WHERE p.run=$1 AND p.line=o.line AND p.comparison IN ('independent','matched') AND p.comparison<>o.result;
