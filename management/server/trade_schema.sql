-- A cut belongs to one source, account and business day. Neither this
-- management sample nor one platform frame certifies a complete trade book.
CREATE TABLE IF NOT EXISTS manager_trade_cuts(
    source text NOT NULL CHECK(source IN ('simulation','platform')),
    day date NOT NULL,
    account_id text NOT NULL REFERENCES manager_accounts(id),
    cutoff bigint NOT NULL CHECK(cutoff>0),
    as_of timestamptz NOT NULL,
    complete boolean NOT NULL DEFAULT false,
    status text NOT NULL CHECK(status IN ('sample','partial')),
    PRIMARY KEY(source,day,account_id)
);
CREATE TABLE IF NOT EXISTS manager_trade_frames(
    day date NOT NULL, account_id text NOT NULL REFERENCES manager_accounts(id),
    frame_id text NOT NULL, cutoff bigint NOT NULL, payload jsonb NOT NULL,
    PRIMARY KEY(day,account_id,frame_id), UNIQUE(day,account_id,cutoff)
);
CREATE TABLE IF NOT EXISTS manager_trade_order_facts(
    source text NOT NULL, day date NOT NULL, account_id text NOT NULL,
    order_id text NOT NULL, at timestamptz NOT NULL,
    market text NOT NULL, product text NOT NULL, contract text NOT NULL,
    strategy text NOT NULL, venue text NOT NULL CHECK(venue IN ('internal','external','platform')),
    side text NOT NULL CHECK(side IN ('买开','卖开')),
    price numeric NOT NULL CHECK(price>0), quantity bigint NOT NULL CHECK(quantity>0),
    canceled bigint NOT NULL CHECK(canceled BETWEEN 0 AND quantity),
    status text NOT NULL CHECK(status IN ('filled','canceled','rejected','pending','abnormal')),
    reason text NOT NULL, multiplier numeric, currency text,
    PRIMARY KEY(source,day,account_id,order_id),
    FOREIGN KEY(source,day,account_id) REFERENCES manager_trade_cuts(source,day,account_id)
);
CREATE TABLE IF NOT EXISTS manager_trade_fill_facts(
    source text NOT NULL, day date NOT NULL, account_id text NOT NULL, order_id text NOT NULL,
    fill_id text NOT NULL, at timestamptz NOT NULL, price numeric NOT NULL CHECK(price>0),
    quantity bigint NOT NULL CHECK(quantity>0),
    PRIMARY KEY(source,day,account_id,fill_id),
    FOREIGN KEY(source,day,account_id,order_id) REFERENCES manager_trade_order_facts(source,day,account_id,order_id)
);
CREATE INDEX IF NOT EXISTS manager_trade_order_fills ON manager_trade_fill_facts(source,day,account_id,order_id);
CREATE TABLE IF NOT EXISTS manager_trade_adjustments(
    source text NOT NULL, day date NOT NULL, account_id text NOT NULL, fill_id text NOT NULL,
    seq bigint NOT NULL CHECK(seq>0), at timestamptz NOT NULL, event text NOT NULL,
    price numeric, quantity bigint NOT NULL, reason text NOT NULL,
    CHECK((event='corrected' AND price IS NOT NULL AND price>0 AND quantity>0)
       OR (event='reversed' AND price IS NULL AND quantity=0)),
    PRIMARY KEY(source,day,account_id,fill_id,seq),
    FOREIGN KEY(source,day,account_id,fill_id) REFERENCES manager_trade_fill_facts(source,day,account_id,fill_id)
);
CREATE TABLE IF NOT EXISTS manager_trade_counter_facts(
    source text NOT NULL, day date NOT NULL, account_id text NOT NULL,
    fill_id text NOT NULL, at timestamptz NOT NULL,
    market text NOT NULL, product text NOT NULL, contract text NOT NULL, side text NOT NULL,
    price numeric NOT NULL CHECK(price>0), quantity bigint NOT NULL CHECK(quantity>0),
    PRIMARY KEY(source,day,account_id,fill_id),
    FOREIGN KEY(source,day,account_id) REFERENCES manager_trade_cuts(source,day,account_id)
);

-- One effective row per original fill, never a UNION of raw quantities and
-- replacements. A reversal is an explicit zero quantity with no effective price.
CREATE OR REPLACE VIEW manager_trade_fills AS
SELECT f.source,f.day,f.account_id,c.cutoff,f.order_id,f.fill_id,f.at,
    o.market,o.product,o.contract,o.strategy,o.venue,o.side,
    f.price AS raw_price,f.quantity AS raw_quantity,
    CASE WHEN a.event IS NULL THEN f.price ELSE a.price END AS price,
    coalesce(a.quantity,f.quantity) AS quantity,coalesce(a.event,'effective') AS status,
    o.multiplier,o.currency,coalesce(a.reason,'') AS reason
FROM manager_trade_fill_facts f
JOIN manager_trade_order_facts o USING(source,day,account_id,order_id)
JOIN manager_trade_cuts c USING(source,day,account_id)
LEFT JOIN LATERAL (
    SELECT event,price,quantity,reason FROM manager_trade_adjustments x
    WHERE (x.source,x.day,x.account_id,x.fill_id)=(f.source,f.day,f.account_id,f.fill_id)
    ORDER BY seq DESC LIMIT 1
) a ON true;

CREATE OR REPLACE VIEW manager_trade_orders AS
SELECT o.source,o.day,o.account_id,c.cutoff,o.order_id,o.at,
       o.market,o.product,o.contract,o.strategy,o.venue,o.side,o.price,o.quantity,o.canceled,
       coalesce((SELECT sum(f.quantity) FROM manager_trade_fills f
          WHERE (f.source,f.day,f.account_id,f.order_id)=(o.source,o.day,o.account_id,o.order_id)),0)::bigint AS filled,
       o.status,o.reason,o.multiplier,o.currency
FROM manager_trade_order_facts o JOIN manager_trade_cuts c USING(source,day,account_id);

-- Only opening fills are supported by these isolated frames. They do not
-- include prior carry or claim to represent any complete portfolio.
CREATE OR REPLACE VIEW manager_trade_positions AS
SELECT source,day,account_id,cutoff,market,product,contract,
    CASE side WHEN '买开' THEN '多' ELSE '空' END AS side,
    sum(quantity)::bigint AS quantity,round(sum(price*quantity)/sum(quantity),8) AS avg_price,
    multiplier,currency,max(at) AS at
FROM manager_trade_fills WHERE quantity>0
GROUP BY source,day,account_id,cutoff,market,product,contract,side,multiplier,currency;

-- The order clock gives submission time. Simulation-only follow-up events
-- have explicit offsets. A platform fill never invents a counter acceptance.
CREATE OR REPLACE VIEW manager_trade_events AS
SELECT o.source,o.day,o.account_id,c.cutoff,o.order_id,''::text AS fill_id,
    o.at+e.delay AS at,e.event,e.reason,e.quantity,o.price
FROM manager_trade_order_facts o JOIN manager_trade_cuts c USING(source,day,account_id)
CROSS JOIN LATERAL (VALUES
    ('submitted',INTERVAL '0 seconds','',o.quantity,true),
    ('accepted',INTERVAL '0.1 seconds','',o.quantity,o.source='simulation' AND o.status IN ('filled','canceled','abnormal')),
    (o.status,INTERVAL '5 seconds',o.reason,CASE WHEN o.status='canceled' THEN o.canceled ELSE o.quantity END,
         o.status IN ('canceled','rejected','pending')),
    ('abnormal',INTERVAL '65 seconds',o.reason,o.quantity,o.status='abnormal')
) AS e(event,delay,reason,quantity,included)
WHERE e.included
UNION ALL
SELECT source,day,account_id,cutoff,order_id,fill_id,at,'fill','',raw_quantity,raw_price FROM manager_trade_fills
UNION ALL
SELECT a.source,a.day,a.account_id,c.cutoff,f.order_id,a.fill_id,a.at,a.event,a.reason,a.quantity,a.price
FROM manager_trade_adjustments a JOIN manager_trade_fill_facts f USING(source,day,account_id,fill_id)
JOIN manager_trade_cuts c USING(source,day,account_id);

-- Counter-side observations are independent facts. Keep both unmatched
-- directions, and distinguish absent observations from an explicit zero.
CREATE OR REPLACE VIEW manager_trade_reconciliation AS
SELECT source,day,account_id,c.cutoff,coalesce(f.order_id,'') AS order_id,fill_id,coalesce(x.at,f.at) AS at,
    coalesce(f.market,x.market) AS market,coalesce(f.product,x.product) AS product,coalesce(f.contract,x.contract) AS contract,
    coalesce(f.strategy,'') AS strategy,'external'::text AS venue,coalesce(f.side,x.side) AS side,
    f.quantity,f.price,x.quantity AS counter_quantity,x.price AS counter_price,
    d.status,CASE d.status WHEN 'extra' THEN '仅有柜台成交' WHEN 'missing' THEN '缺少柜台成交'
       WHEN 'difference' THEN '合约、方向或有效量价不符' ELSE '' END AS reason
FROM (SELECT * FROM manager_trade_fills WHERE venue='external') f
FULL JOIN manager_trade_counter_facts x USING(source,day,account_id,fill_id)
JOIN manager_trade_cuts c USING(source,day,account_id)
CROSS JOIN LATERAL (SELECT CASE WHEN f.fill_id IS NULL THEN 'extra' WHEN x.fill_id IS NULL THEN 'missing'
    WHEN (f.market,f.product,f.contract,f.side,f.quantity,f.price) IS DISTINCT FROM
         (x.market,x.product,x.contract,x.side,x.quantity,x.price) THEN 'difference' ELSE 'matched' END AS status) d;

-- Standalone historical and current samples for the original eleven accounts.
