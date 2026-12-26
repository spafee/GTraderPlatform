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
INSERT INTO manager_trade_cuts(source,day,account_id,cutoff,as_of,complete,status)
SELECT 'simulation',d.day,a.id,1000,(d.day+TIME '15:00') AT TIME ZONE 'Asia/Shanghai',false,'sample'
FROM manager_accounts a CROSS JOIN (VALUES(DATE '2026-12-24'),(DATE '2026-12-25')) d(day)
WHERE a.id IN (SELECT n::text FROM generate_series(8001001,8001011) n)
  AND EXISTS(SELECT FROM manager_history WHERE account_id=a.id)
ON CONFLICT DO NOTHING;

INSERT INTO manager_trade_order_facts(source,day,account_id,order_id,at,market,product,contract,strategy,venue,
    side,price,quantity,canceled,status,reason,multiplier,currency)
SELECT source,day,account_id,account_id||'-'||ref||CASE WHEN day='2026-12-24' THEN '-D24' ELSE '' END,
    (day+ts) AT TIME ZONE 'Asia/Shanghai','CFFEX','IF','IF2701',strategy,venue,'买开',
    (CASE WHEN day='2026-12-24' THEN 4135.0 ELSE 4142.0 END)+(account_id::int-8001001)*0.2+price_delta,
    quantity,canceled,order_status,reason,300,'CNY'
FROM manager_trade_cuts CROSS JOIN (VALUES
    ('O1',TIME '09:38:20','GRID','internal',0.2,3,0,'filled',''),
    ('O2',TIME '13:21:04','TREND','external',0.4,2,1,'canceled','部分成交后撤销余量')
) s(ref,ts,strategy,venue,price_delta,quantity,canceled,order_status,reason)
WHERE source='simulation' AND day IN ('2026-12-24','2026-12-25')
ON CONFLICT DO NOTHING;
INSERT INTO manager_trade_fill_facts(source,day,account_id,order_id,fill_id,at,price,quantity)
SELECT source,day,account_id,account_id||'-'||parent||suffix,account_id||'-'||ref||suffix,
    (day+ts) AT TIME ZONE 'Asia/Shanghai',
    (CASE WHEN day='2026-12-24' THEN 4135.0 ELSE 4142.0 END)+(account_id::int-8001001)*0.2+price_delta,qty
FROM manager_trade_cuts CROSS JOIN (VALUES
    ('F1','O1',TIME '09:38:21',0.0,2),('F2','O1',TIME '09:38:23',0.2,1),('F3','O2',TIME '13:21:05',0.4,1)
) s(ref,parent,ts,price_delta,qty)
CROSS JOIN LATERAL (SELECT CASE WHEN day='2026-12-24' THEN '-D24' ELSE '' END AS suffix) t
WHERE source='simulation' AND day IN ('2026-12-24','2026-12-25')
ON CONFLICT DO NOTHING;

INSERT INTO manager_trade_order_facts(source,day,account_id,order_id,at,market,product,contract,strategy,venue,
    side,price,quantity,canceled,status,reason,multiplier,currency)
SELECT 'simulation',DATE '2026-12-25','8001001','8001001-'||ref,ts AT TIME ZONE 'Asia/Shanghai',
    'CFFEX','IC','IC2701','PAIR',venue,side,price,qty,0,status,reason,200,'CNY'
FROM (VALUES
    ('O3',TIMESTAMP '2026-12-25 14:28:10','internal','卖开',6120.0,2,'filled',''),
    ('O4',TIMESTAMP '2026-12-25 14:30:00','external','买开',6119.8,1,'abnormal','成交冲销后待核对'),
    ('O5',TIMESTAMP '2026-12-25 14:40:00','external','买开',6121.0,4,'rejected','模拟柜台拒绝：超出单笔手数限制'),
    ('O6',TIMESTAMP '2026-12-25 14:50:00','external','卖开',6120.2,1,'pending','未收到最终回报，保留冻结')
) s(ref,ts,venue,side,price,qty,status,reason)
ON CONFLICT DO NOTHING;
INSERT INTO manager_trade_fill_facts(source,day,account_id,order_id,fill_id,at,price,quantity) VALUES
 ('simulation','2026-12-25','8001001','8001001-O3','8001001-F4','2026-12-25 14:28:11+08',6120.0,2),
 ('simulation','2026-12-25','8001001','8001001-O4','8001001-F5','2026-12-25 14:30:01+08',6119.8,1)
ON CONFLICT DO NOTHING;
INSERT INTO manager_trade_adjustments(source,day,account_id,fill_id,seq,at,event,price,quantity,reason) VALUES
 ('simulation','2026-12-25','8001001','8001001-F4',1,'2026-12-25 14:29:00+08','corrected',6120.2,2,'模拟撮合价格更正'),
 ('simulation','2026-12-25','8001001','8001001-F5',1,'2026-12-25 14:31:00+08','reversed',NULL,0,'模拟柜台撤销错报成交')
ON CONFLICT DO NOTHING;
INSERT INTO manager_trade_counter_facts(source,day,account_id,fill_id,at,market,product,contract,side,price,quantity)
SELECT source,day,account_id,account_id||'-F3'||CASE WHEN day='2026-12-24' THEN '-D24' ELSE '' END,
    (day+TIME '13:21:06') AT TIME ZONE 'Asia/Shanghai','CFFEX','IF','IF2701','买开',
    CASE WHEN day='2026-12-24' THEN 4135.4 WHEN account_id='8001001' THEN 4142.6 ELSE 4142.4 END
        +(account_id::int-8001001)*0.2,1
FROM manager_trade_cuts
WHERE source='simulation' AND day IN ('2026-12-24','2026-12-25')
ON CONFLICT DO NOTHING;
INSERT INTO manager_trade_counter_facts(source,day,account_id,fill_id,at,market,product,contract,side,price,quantity) VALUES
 ('simulation','2026-12-25','8001001','8001001-X1','2026-12-25 14:45:00+08','CFFEX','IC','IC2701','卖开',6120.0,1)
ON CONFLICT DO NOTHING;
