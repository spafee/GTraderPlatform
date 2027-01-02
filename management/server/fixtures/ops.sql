INSERT INTO manager_ops_region(code,country,area,regulator) VALUES
    ('UNKNOWN','待补全','待补全','待补全'),
    ('CN','中国','中国内地','境内期货市场')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_category(code,name) VALUES
    ('UNKNOWN','待补全'), ('INDEX','股指期货'), ('METAL','金属期货'),
    ('AGRI','农产品期货'), ('OPTION','期权')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_currency(code,name,digits,rounding) VALUES
    ('CNY','人民币',2,'half_up'), ('USD','美元',2,'half_up'), ('HKD','港元',2,'half_up'),
    ('EUR','欧元',2,'half_up'), ('JPY','日元',0,'half_up')
ON CONFLICT DO NOTHING;
-- Synthetic fixtures only. Existing edits survive repeated startup.
INSERT INTO manager_ops_exchange (code, name, timezone, region) VALUES
    ('CFFEX','中国金融期货交易所','Asia/Shanghai','CN'),
    ('DCE','大连商品交易所','Asia/Shanghai','CN'),
    ('SHFE','上海期货交易所','Asia/Shanghai','CN')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_product (code, market, name, currency, category) VALUES
    ('IF','CFFEX','沪深 300 股指期货','CNY','INDEX'),
    ('IC','CFFEX','中证 500 股指期货','CNY','INDEX'),
    ('AG','SHFE','白银','CNY','METAL'),
    ('M','DCE','豆粕','CNY','AGRI'),
    ('MOCKOPT','CFFEX','模拟期权','CNY','OPTION')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_contract (code, product, expires, multiplier, tick) VALUES
    ('IF2701','IF','2027-01-15',300,0.2),
    ('IC2701','IC','2027-01-15',200,0.2),
    ('AG2703','AG','2027-03-15',15,1),
    ('M2705','M','2027-05-17',10,1),
    ('MOCKOPT2701C','MOCKOPT','2027-01-15',100,0.2)
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_lifecycle(contract,day,stage,note) VALUES
    ('IF2701','2026-12-01','listed','模拟上市')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_option(contract,underlying,strike,side,exercise) VALUES
    ('MOCKOPT2701C','IF2701',4000,'call','european')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_rule(contract,day,minlots,maxlots,lowerlimit,upperlimit) VALUES
    ('IF2701','2026-12-25',1,100,3600,4400)
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_price(contract,day,prevclose,prevsettle,settlement) VALUES
    ('IF2701','2026-12-25',3999.8,4000.0,4002.4)
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_mapping(counter,entity,internal,external) VALUES
    ('DEMO','exchange','CFFEX','DEMO-CFFEX'),('DEMO','product','IF','DEMO-IF'),('DEMO','contract','IF2701','DEMO-IF2701')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_fx (base, quote, day, basis, rate) VALUES
    ('USD','CNY','2026-12-25','legacy',7.20150000),
    ('HKD','CNY','2026-12-25','legacy',0.92410000),
    ('EUR','CNY','2026-12-25','legacy',7.65800000),
    ('USD','CNY','2026-12-24','settlement',7.21000000),
    ('USD','CNY','2026-12-25','realtime',7.20210000),
    ('USD','CNY','2026-12-25','settlement',7.20190000)
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_calendar (market, day, state, note, daytype)
SELECT code, DATE '2026-12-25' + n,
       CASE WHEN n IN (1,2) THEN 'closed' ELSE 'open' END,
       CASE WHEN n IN (1,2) THEN '模拟休市' ELSE '模拟交易日' END,
       CASE WHEN n IN (1,2) THEN 'holiday' ELSE 'workday' END
FROM manager_ops_exchange CROSS JOIN generate_series(-1,3) AS n
WHERE code IN ('CFFEX','DCE','SHFE')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_parameter (market, setting, day, value)
SELECT code, setting, DATE '2026-12-01', value
FROM manager_ops_exchange CROSS JOIN (VALUES ('riskAlert',65),('maxLots',100)) AS t(setting,value)
WHERE code IN ('CFFEX','DCE','SHFE')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_session (market,day,slot,phase,startday,starttime,endday,endtime)
SELECT market,day,slot,phase,day+offset_days,starttime,day,endtime
FROM manager_ops_calendar CROSS JOIN (VALUES
    ('AUCTION','auction',0,'09:25','09:30'),
    ('AM','day',0,'09:30','11:30'),
    ('BREAK','break',0,'11:30','13:00'),
    ('PM','day',0,'13:00','15:00'),
    ('NIGHT','night',-1,'21:00','02:30')
) AS s(slot,phase,offset_days,starttime,endtime)
WHERE market IN ('CFFEX','SHFE','DCE') AND state='open'
  AND day IN ('2026-12-24','2026-12-25','2026-12-28')
  AND (phase<>'night' OR market='SHFE')
  AND NOT EXISTS (SELECT FROM manager_ops_session)
ON CONFLICT DO NOTHING;

INSERT INTO manager_ops_productsession(market,product,day,slot,arrangement,openat,closeat)
 SELECT s.market,p.code,s.day,s.slot,'inherit','',''
 FROM manager_ops_session s JOIN manager_ops_product p ON p.market=s.market
 WHERE s.market='SHFE' AND p.code='AG' AND s.day='2026-12-24' AND s.slot='AM'
 ON CONFLICT DO NOTHING;

INSERT INTO manager_ops_productspec(product,multiplier,tick,tradeunit)
 SELECT p.code,v.multiplier,v.tick,v.tradeunit FROM manager_ops_product p JOIN
 (VALUES ('AG',15,1,'千克/手'),('IF',300,0.2,'元/点/手')) AS v(code,multiplier,tick,tradeunit)
 ON p.code=v.code
 ON CONFLICT DO NOTHING;
