-- Segment reconciliation for the version 11 offline fixed per-lot model.
-- Never add balances across cutoffs. Decimal words stay exact in PostgreSQL.
WITH source AS (
 SELECT body b,body->>'kind' k,body->>'generation' g,body->>'account' a,body->>'cut' cutoff
 FROM checked
), sums AS (
 SELECT g,a,cutoff,
  sum((b->>'internal')::numeric+(b->>'external')::numeric) FILTER(WHERE k='order') oms,
  sum((b->>'reserved')::numeric) FILTER(WHERE k='order') held,
  count(*) FILTER(WHERE k='order') orders,
  count(*) FILTER(WHERE k='cost') costs,
  sum((b->>'lots')::numeric) FILTER(WHERE k='effective') fills,
  sum((b->>'fee')::numeric) FILTER(WHERE k='cost') fees,
  sum((b->>'used_margin')::numeric) FILTER(WHERE k='cost') used,
  sum((b->>'frozen_margin')::numeric) FILTER(WHERE k='cost') frozen,
  sum((b->>'frozen_fees')::numeric) FILTER(WHERE k='cost') frozenfees,
  bool_and(b->>'receipt'='confirmed') confirmed
 FROM source GROUP BY g,a,cutoff
), comparisons AS (
 SELECT *, (b->>'filled')::numeric filled,
  (b->>'working')::numeric working, (b->>'fee')::numeric fee,
  (b->>'used_margin')::numeric margin, (b->>'balance')::numeric balance,
  (b->>'available')::numeric available
 FROM sums JOIN source USING(g,a,cutoff) WHERE k='funds'
)
INSERT INTO manager_v2_proofs
SELECT $1,(SELECT max(line) FROM checked)+row_number() OVER(ORDER BY g,a,cutoff),
 (b->>'day')::date,a,'capital',
 b||jsonb_build_object('kind','capital','oms_lots',oms::text,'effective_lots',fills::text,
 'order_fee',fees::text,'order_margin',used::text,'order_held',held::text,
 'available_delta',(available-(balance-used-frozen-frozenfees))::text,
 'fee_delta',(fee-fees)::text,'margin_delta',(margin-used)::text),
 CASE WHEN NOT confirmed THEN 'unknown'
 WHEN orders<>costs OR orders=0 OR (fills IS NULL AND filled<>0) THEN 'missing'
 WHEN oms=filled AND (fills=filled OR (filled=0 AND fills IS NULL))
 AND held=working AND used=margin AND fees=fee
 AND fee=filled*(b->>'fee_rate')::numeric AND margin=filled*(b->>'margin_rate')::numeric
 AND frozen=(b->>'frozen_margin')::numeric AND frozenfees=(b->>'frozen_fees')::numeric
 AND available=balance-used-frozen-frozenfees AND balance=(b->>'opening')::numeric-fee
 THEN 'matched' ELSE 'mismatch' END
FROM comparisons
