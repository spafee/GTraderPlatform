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
