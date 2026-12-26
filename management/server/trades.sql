-- One isolated buy-to-open example per original funded fixture. There is no
-- write path or counter acknowledgment. Never infer the real portfolio or
-- margin from this subset, or create fills for a subsequently added account.
WITH sample AS (
    SELECT id, 'CFFEX' AS market, 'IF2701' AS contract,
           4142.0 + n * 0.2 AS base
    FROM generate_series(0, 10) AS seed(n)
    JOIN manager_accounts ON id = (8001001 + n)::text
    WHERE id = $1 AND EXISTS (
        SELECT 1 FROM manager_history WHERE account_id = $1
    )
), orders AS (
    SELECT s.id || '-' || o.ref AS id, o.time, s.market, s.contract,
           '买开' AS side, (s.base + o.price_delta)::text AS price,
           o.qty::text AS quantity, o.canceled::text AS canceled,
           CASE WHEN o.canceled=0 THEN '全部成交' ELSE '部分成交已撤余量' END AS status
    FROM sample s CROSS JOIN (VALUES
        ('O1','09:38:20',0.2,3,0),
        ('O2','13:21:04',0.4,2,1)
    ) AS o(ref,time,price_delta,qty,canceled)
), fills AS (
    SELECT s.id || '-' || f.ref AS id, o.id AS "orderId", f.time, o.market,
           o.contract, o.side, (s.base + f.price_delta)::text AS price,
           f.qty::text AS quantity
    FROM sample s CROSS JOIN (VALUES
        ('F1','O1','09:38:21',0.0,2),
        ('F2','O1','09:38:23',0.2,1),
        ('F3','O2','13:21:05',0.4,1)
    ) AS f(ref,parent,time,price_delta,qty)
    JOIN orders o ON o.id = s.id || '-' || f.parent
), positions AS (
    SELECT market, contract, '多' AS side, sum(quantity::integer)::text AS quantity,
           round(sum(quantity::integer * price::numeric) / sum(quantity::integer), 2)::text AS "avgPrice"
    FROM fills GROUP BY market, contract
), reports AS (
    SELECT o.*, (SELECT sum(quantity::integer)::text FROM fills WHERE "orderId" = o.id) AS filled
    FROM orders o
)
SELECT
    COALESCE((SELECT jsonb_agg(r ORDER BY r.time DESC) FROM reports r), '[]'),
    COALESCE((SELECT jsonb_agg(f ORDER BY f.time DESC) FROM fills f), '[]'),
    COALESCE((SELECT jsonb_agg(p) FROM positions p), '[]')
FROM manager_accounts WHERE id = $1 AND ($2::boolean OR group_name=ANY($3::text[]) OR id=ANY($4::text[]));
