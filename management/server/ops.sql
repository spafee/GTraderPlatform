-- Offline reference and configuration records. No trade authority or delivery receipt.
CREATE TABLE IF NOT EXISTS manager_ops_exchange (
    code text PRIMARY KEY,
    name text NOT NULL,
    timezone text NOT NULL,
    version integer NOT NULL DEFAULT 1
);

CREATE TABLE IF NOT EXISTS manager_ops_product (
    code text PRIMARY KEY,
    market text NOT NULL REFERENCES manager_ops_exchange(code),
    name text NOT NULL,
    currency text NOT NULL,
    version integer NOT NULL DEFAULT 1
);

CREATE TABLE IF NOT EXISTS manager_ops_contract (
    code text PRIMARY KEY,
    product text NOT NULL REFERENCES manager_ops_product(code),
    expires date NOT NULL,
    multiplier integer NOT NULL CHECK (multiplier > 0),
    tick numeric NOT NULL CHECK (tick > 0),
    version integer NOT NULL DEFAULT 1
);

CREATE TABLE IF NOT EXISTS manager_ops_fx (
    base text NOT NULL,
    quote text NOT NULL CHECK (quote <> base),
    day date NOT NULL,
    rate numeric NOT NULL CHECK (rate > 0),
    version integer NOT NULL DEFAULT 1,
    PRIMARY KEY (base, quote, day)
);

CREATE TABLE IF NOT EXISTS manager_ops_calendar (
    market text NOT NULL REFERENCES manager_ops_exchange(code),
    day date NOT NULL,
    state text NOT NULL CHECK (state IN ('open', 'closed')),
    note text NOT NULL,
    version integer NOT NULL DEFAULT 1,
    PRIMARY KEY (market, day)
);

CREATE TABLE IF NOT EXISTS manager_ops_parameter (
    market text NOT NULL REFERENCES manager_ops_exchange(code),
    setting text NOT NULL CHECK (setting IN ('riskAlert', 'maxLots')),
    day date NOT NULL,
    value numeric NOT NULL CHECK (value > 0),
    version integer NOT NULL DEFAULT 1,
    PRIMARY KEY (market, setting, day)
);

INSERT INTO manager_ops_exchange (code, name, timezone) VALUES
    ('CFFEX','中国金融期货交易所','Asia/Shanghai'),
    ('DCE','大连商品交易所','Asia/Shanghai'),
    ('SHFE','上海期货交易所','Asia/Shanghai')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_product (code, market, name, currency) VALUES
    ('IF','CFFEX','沪深 300 股指期货','CNY'),
    ('IC','CFFEX','中证 500 股指期货','CNY'),
    ('AG','SHFE','白银','CNY'),
    ('M','DCE','豆粕','CNY')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_contract (code, product, expires, multiplier, tick) VALUES
    ('IF2701','IF','2027-01-15',300,0.2),
    ('IC2701','IC','2027-01-15',200,0.2),
    ('AG2703','AG','2027-03-15',15,1),
    ('M2705','M','2027-05-17',10,1)
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_fx (base, quote, day, rate) VALUES
    ('USD','CNY','2026-12-25',7.20150000),
    ('HKD','CNY','2026-12-25',0.92410000),
    ('EUR','CNY','2026-12-25',7.65800000)
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_calendar (market, day, state, note)
SELECT code, DATE '2026-12-25' + n,
       CASE WHEN n IN (1,2) THEN 'closed' ELSE 'open' END,
       CASE WHEN n IN (1,2) THEN '模拟休市' ELSE '模拟交易日' END
FROM manager_ops_exchange CROSS JOIN generate_series(-1,3) AS n
WHERE code IN ('CFFEX','DCE','SHFE')
ON CONFLICT DO NOTHING;
INSERT INTO manager_ops_parameter (market, setting, day, value)
SELECT code, setting, DATE '2026-12-01', value
FROM manager_ops_exchange CROSS JOIN (VALUES ('riskAlert',65),('maxLots',100)) AS t(setting,value)
WHERE code IN ('CFFEX','DCE','SHFE')
ON CONFLICT DO NOTHING;
