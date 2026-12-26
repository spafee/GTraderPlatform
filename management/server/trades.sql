-- Backward-compatible IF-only drawer. It cannot borrow platform observations
-- or synthesize an example for a new account without projected facts.
WITH visible AS (
    SELECT id FROM manager_accounts WHERE id=$1 AND ($2::boolean OR group_name=ANY($3::text[]) OR id=ANY($4::text[]))
), orders AS (
    SELECT order_id AS id,to_char(at AT TIME ZONE 'Asia/Shanghai','HH24:MI:SS') AS time,
           market,contract,side,price::text,quantity::text,filled::text,canceled::text,
           CASE status WHEN 'filled' THEN '全部成交' WHEN 'canceled' THEN '部分成交已撤余量' ELSE status END AS status
    FROM manager_trade_orders WHERE source='simulation' AND day='2026-12-25' AND account_id=$1 AND contract='IF2701'
), fills AS (
    SELECT fill_id AS id,order_id AS "orderId",to_char(at AT TIME ZONE 'Asia/Shanghai','HH24:MI:SS') AS time,
           market,contract,side,price::text,quantity::text
    FROM manager_trade_fills WHERE source='simulation' AND day='2026-12-25' AND account_id=$1 AND contract='IF2701' AND quantity>0
), positions AS (
    SELECT market,contract,side,quantity::text,round(avg_price,2)::text AS "avgPrice"
    FROM manager_trade_positions WHERE source='simulation' AND day='2026-12-25' AND account_id=$1 AND contract='IF2701'
)
SELECT coalesce((SELECT jsonb_agg(o ORDER BY time DESC) FROM orders o),'[]'),
       coalesce((SELECT jsonb_agg(f ORDER BY time DESC) FROM fills f),'[]'),
       coalesce((SELECT jsonb_agg(p) FROM positions p),'[]')
FROM visible;
