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
), observed_fills AS (
 SELECT body->>'venue' venue,body->>'venue_session' session_id,body->>'execution' execution,
   count(*) fills,min(seq) first_fill,any_value(body->>'side') observed_side
 FROM manager_v2_events WHERE run=$1 AND kind='fill' GROUP BY 1,2,3
), numbered AS (
 -- Every event occupies a sequence number, including unrelated refusals.
 SELECT seq,day,account,kind,body,seq-row_number() OVER (ORDER BY seq) gaps
 FROM manager_v2_events WHERE run=$1
), history AS (
 -- A visible fill anchors revision zero. An absent prefix stays unknown.
 SELECT *,lag(CASE WHEN kind='fill' THEN 0 ELSE (body->>'revision')::numeric END) OVER target previous_revision,
   lag(CASE WHEN kind='correction' THEN body END) OVER target previous_change,
   count(*) FILTER (WHERE kind='fill') OVER (target ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) fill_count,
   lag(gaps,1,0::numeric) OVER target previous_gaps
 FROM numbered WHERE kind IN ('fill','correction')
 WINDOW target AS (PARTITION BY body->>'venue',body->>'venue_session',body->>'execution' ORDER BY seq)
), source_slots AS (
 -- Other executions may occupy the same correction stream. A duplicate
 -- occupies one number and is still diagnosed by source_copies below.
 SELECT *, (body->>'source_sequence')::numeric - dense_rank() OVER (
   PARTITION BY body->>'producer',body->>'epoch' ORDER BY (body->>'source_sequence')::numeric
 ) free_slots
 FROM history WHERE kind='correction'
), changes AS (
 -- A sealed execution has only its last revision. Associate every visible
 -- change by target before comparing the terminal change by source.
 -- A second fill can invalidate the account resolved by an earlier snapshot.
 SELECT seq,day,CASE WHEN fill_count=1 THEN account ELSE '' END account,
   body b,previous_revision,previous_change,gaps,previous_gaps,
   (body->>'prior')::numeric-coalesce(previous_revision,0) missing,
   free_slots,lag(free_slots,1,0::numeric) OVER (
     PARTITION BY body->>'venue',body->>'venue_session',body->>'execution' ORDER BY seq
   ) previous_free,
   count(*) OVER (PARTITION BY body->>'producer',body->>'epoch',body->>'source_sequence') source_copies,
   count(*) OVER (PARTITION BY body->>'venue',body->>'venue_session',body->>'correction') id_copies
 FROM source_slots
), claims AS (
 -- Each hidden revision needs a distinct observation and a distinct
 -- source number. Use ranks among vacant numbers, never expand a gap.
 SELECT seq,missing,stream,lo,hi
 FROM changes CROSS JOIN LATERAL (VALUES
   ('observations',previous_gaps,gaps),
   (concat('source/',b->>'producer','/',b->>'epoch'),previous_free,free_slots)
 ) slot(stream,lo,hi)
 -- A claim that cannot fit on its own still competes with every
 -- overlapping claim. Only empty or reversed windows share no ranks.
 WHERE missing>0 AND hi>lo
), boundaries AS (
 -- Disjoint windows cannot compete. Do not propagate a mismatch into
 -- another group or into a revision with no missing predecessor.
 SELECT *,max(hi) OVER (PARTITION BY stream ORDER BY lo,seq
   ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING) prior_end
 FROM claims
), groups_of_claims AS (
 SELECT *,count(*) FILTER (WHERE prior_end IS NULL OR lo>=prior_end)
   OVER (PARTITION BY stream ORDER BY lo,seq) component
 FROM boundaries
), disputed AS (
 SELECT unnest(array_agg(seq)) seq FROM groups_of_claims
 GROUP BY stream,component
 HAVING count(*)>1 AND NOT manager_revision_slots_fit(array_agg(ARRAY[lo,hi,missing] ORDER BY hi,seq))
), targets AS MATERIALIZED (
 -- Pair both sets once, even before PostgreSQL has statistics for this run.
 -- Missing observations and missing targets are different outcomes.
 SELECT c.*,s.venue,s.session_id,s.execution,s.original_fill f
 FROM changes c FULL JOIN sealed s
 ON (s.venue,s.session_id,s.execution)=(b->>'venue',b->>'venue_session',b->>'execution')
), extras AS (
 -- Continue below the ordinary extras. A reported account is not proof of ownership.
 INSERT INTO manager_v2_proofs
 SELECT $1,(SELECT least(0,min(line)) FROM manager_v2_proofs WHERE run=$1)-row_number() OVER (ORDER BY seq),
   day,account,'correction',
   jsonb_strip_nulls(jsonb_build_object(
     'kind','correction','observed_sequence',seq::text,'day',b->>'day','generation',b->>'generation',
     'reported_account',b->>'account','account',account,'instrument',b->>'instrument','order',b->>'order',
     'book',b->>'book','venue',b->>'venue','venue_session',b->>'venue_session','execution',b->>'execution',
     'producer',b->>'producer','epoch',b->>'epoch','source_sequence',b->>'source_sequence',
     'correction',b->>'correction','prior',b->>'prior','revision',b->>'revision',
     'change',b->>'change','lots',b->>'lots','price_ticks',b->>'price_ticks')),'extra'
 FROM targets WHERE seq IS NOT NULL AND venue IS NULL
), revisions AS (
 SELECT venue,session_id,execution,min(seq) first_change,count(*) nchanges,count(DISTINCT b->>'prior') predecessors,
   bool_or(source_copies>1 OR id_copies>1) repeated,
   bool_and(((b->>'revision')::numeric=(b->>'prior')::numeric+1
     AND missing BETWEEN 0 AND gaps-previous_gaps
     AND missing<=free_slots-previous_free
     AND seq NOT IN (SELECT seq FROM disputed)
     AND (previous_change IS NULL OR (
       (b->>'producer',b->>'epoch')=(previous_change->>'producer',previous_change->>'epoch')
       AND (b->>'source_sequence')::numeric>(previous_change->>'source_sequence')::numeric))
     AND (b->>'day',b->>'generation',b->>'book')=(f->>'day',f->>'generation',f->>'book')
     AND CASE b->>'change'
       WHEN 'reverse' THEN NOT b ?| ARRAY['account','instrument','order','lots','price_ticks']
       WHEN 'replace' THEN b->>'lots'<>'0' AND b->>'price_ticks'<>'0'
         AND (b->>'account',b->>'instrument',b->>'order')=(f->>'account',f->>'instrument',f->>'order')
     END) IS TRUE) valid_steps,
   max((b->>'revision')::numeric) last_revision
 FROM targets WHERE seq IS NOT NULL AND venue IS NOT NULL GROUP BY 1,2,3
), corrections AS (
 SELECT b->>'producer' producer,b->>'epoch' epoch,b->>'source_sequence' seq,
        count(*) copies,any_value(b) b
 FROM changes GROUP BY 1,2,3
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
   WHEN nchanges>0 OR f ?| ARRAY['producer','epoch','source_sequence','prior','change_revision']
     OR (f->>'lots',f->>'ticks') IS DISTINCT FROM (f->>'original',f->>'original_ticks') THEN 'mismatch'
   ELSE 'independent' END
 WHEN b IS NULL THEN 'missing'
 WHEN copies<>1 OR repeated OR nchanges<>predecessors THEN 'duplicate'
 WHEN first_change<first_fill OR valid_steps IS NOT TRUE OR last_revision::text IS DISTINCT FROM f->>'change_revision' THEN 'mismatch'
 WHEN (b->>'day',b->>'generation',b->>'venue',b->>'venue_session',b->>'execution',b->>'correction',b->>'prior',b->>'revision')
 IS DISTINCT FROM (f->>'day',f->>'generation',f->>'venue',f->>'session',f->>'execution',f->>'correction',f->>'prior',f->>'change_revision') THEN 'mismatch'
 WHEN b->>'change'='reverse' THEN CASE WHEN f->>'lots'='0' AND NOT (f?'ticks') THEN 'matched' ELSE 'mismatch' END
 WHEN b->>'change' IS DISTINCT FROM 'replace' OR (b->>'account',b->>'instrument',b->>'order',b->>'lots',b->>'price_ticks')
 IS DISTINCT FROM (f->>'account',f->>'instrument',f->>'order',f->>'lots',f->>'ticks') THEN 'mismatch'
 ELSE 'matched' END result
 FROM candidates
 LEFT JOIN sealed ON (venue,session_id,execution)=(f->>'venue',f->>'session',f->>'execution')
 LEFT JOIN observed_fills USING (venue,session_id,execution)
 LEFT JOIN revisions USING (venue,session_id,execution)
)
UPDATE manager_v2_proofs p SET comparison=o.result FROM outcomes o
 WHERE p.run=$1 AND p.line=o.line AND p.comparison IN ('independent','matched') AND p.comparison<>o.result;
