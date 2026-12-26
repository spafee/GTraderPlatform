-- Offline reference and configuration records. No trade authority or delivery receipt.
CREATE TABLE IF NOT EXISTS manager_ops_region (
    code text PRIMARY KEY,
    country text NOT NULL,
    area text NOT NULL,
    regulator text NOT NULL,
    version integer NOT NULL DEFAULT 1
);
CREATE TABLE IF NOT EXISTS manager_ops_category (
    code text PRIMARY KEY,
    name text NOT NULL,
    version integer NOT NULL DEFAULT 1
);
CREATE TABLE IF NOT EXISTS manager_ops_currency (
    code text PRIMARY KEY CHECK (code ~ '^[A-Z]{3}$'),
    name text NOT NULL,
    -- Imported unclassified currencies stay incomplete until reviewed.
    digits smallint CHECK (digits BETWEEN 0 AND 8),
    rounding text CHECK (rounding IN ('half_up','half_even','truncate')),
    version integer NOT NULL DEFAULT 1,
    CHECK ((digits IS NULL) = (rounding IS NULL))
);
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

-- Upgrade the original six-table schema in the same startup transaction.
-- Preserve existing versions, rates and identities. An old rate of unknown
-- provenance can never satisfy a request for a settlement or realtime rate.
DO $$
BEGIN
    IF NOT EXISTS (SELECT FROM pg_attribute WHERE attrelid='manager_ops_fx'::regclass AND attname='basis' AND NOT attisdropped) THEN
        INSERT INTO manager_ops_currency(code,name)
            SELECT code,'待补全' FROM (
                SELECT currency AS code FROM manager_ops_product
                UNION SELECT base FROM manager_ops_fx
                UNION SELECT quote FROM manager_ops_fx
            ) AS legacy
        ON CONFLICT DO NOTHING;
        ALTER TABLE manager_ops_exchange ADD COLUMN region text NOT NULL DEFAULT 'UNKNOWN' REFERENCES manager_ops_region(code);
        ALTER TABLE manager_ops_product
            ADD COLUMN category text NOT NULL DEFAULT 'UNKNOWN' REFERENCES manager_ops_category(code),
            ADD FOREIGN KEY (currency) REFERENCES manager_ops_currency(code);
        ALTER TABLE manager_ops_fx
            ADD COLUMN basis text NOT NULL DEFAULT 'legacy' CHECK (basis IN ('legacy','realtime','settlement')),
            DROP CONSTRAINT manager_ops_fx_pkey,
            ADD PRIMARY KEY (base,quote,day,basis),
            ADD FOREIGN KEY (base) REFERENCES manager_ops_currency(code),
            ADD FOREIGN KEY (quote) REFERENCES manager_ops_currency(code);
        ALTER TABLE manager_ops_calendar ADD COLUMN daytype text;
        UPDATE manager_ops_calendar SET daytype=CASE state WHEN 'open' THEN 'workday' ELSE 'holiday' END;
        ALTER TABLE manager_ops_calendar ALTER COLUMN daytype SET NOT NULL,
            ADD CHECK (daytype='special' OR daytype='workday' AND state='open' OR daytype='holiday' AND state='closed');
    END IF;
END $$;

CREATE TABLE IF NOT EXISTS manager_ops_lifecycle (
    contract text NOT NULL REFERENCES manager_ops_contract(code),
    day date NOT NULL,
    stage text NOT NULL CHECK (stage IN ('listed','suspended','resumed','expired','delivered','delisted')),
    note text NOT NULL,
    version integer NOT NULL DEFAULT 1,
    PRIMARY KEY (contract,day)
);
CREATE TABLE IF NOT EXISTS manager_ops_option (
    contract text PRIMARY KEY REFERENCES manager_ops_contract(code),
    underlying text NOT NULL REFERENCES manager_ops_contract(code) CHECK (underlying <> contract),
    strike numeric NOT NULL CHECK (strike > 0),
    side text NOT NULL CHECK (side IN ('call','put')),
    exercise text NOT NULL CHECK (exercise IN ('european','american')),
    version integer NOT NULL DEFAULT 1
);
CREATE TABLE IF NOT EXISTS manager_ops_rule (
    contract text NOT NULL REFERENCES manager_ops_contract(code),
    day date NOT NULL,
    minlots integer NOT NULL CHECK (minlots > 0),
    maxlots integer NOT NULL CHECK (maxlots >= minlots),
    lowerlimit numeric NOT NULL CHECK (lowerlimit > 0),
    upperlimit numeric NOT NULL CHECK (upperlimit > lowerlimit),
    version integer NOT NULL DEFAULT 1,
    PRIMARY KEY (contract,day)
);
CREATE TABLE IF NOT EXISTS manager_ops_price (
    contract text NOT NULL REFERENCES manager_ops_contract(code),
    day date NOT NULL,
    prevclose numeric NOT NULL CHECK (prevclose > 0),
    prevsettle numeric NOT NULL CHECK (prevsettle > 0),
    settlement numeric NOT NULL CHECK (settlement > 0),
    version integer NOT NULL DEFAULT 1,
    PRIMARY KEY (contract,day)
);
CREATE TABLE IF NOT EXISTS manager_ops_mapping (
    counter text NOT NULL,
    entity text NOT NULL CHECK (entity IN ('exchange','product','contract')),
    internal text NOT NULL,
    external text NOT NULL,
    version integer NOT NULL DEFAULT 1,
    PRIMARY KEY (counter,entity,internal),
    UNIQUE (counter,entity,external),
    exchange_code text GENERATED ALWAYS AS (CASE entity WHEN 'exchange' THEN internal END) STORED REFERENCES manager_ops_exchange(code),
    product_code text GENERATED ALWAYS AS (CASE entity WHEN 'product' THEN internal END) STORED REFERENCES manager_ops_product(code),
    contract_code text GENERATED ALWAYS AS (CASE entity WHEN 'contract' THEN internal END) STORED REFERENCES manager_ops_contract(code)
);
CREATE TABLE IF NOT EXISTS manager_ops_session (
    market text NOT NULL,
    day date NOT NULL,
    slot text NOT NULL,
    phase text NOT NULL CHECK (phase IN ('day','night','auction','break')),
    startday date NOT NULL,
    starttime text NOT NULL CHECK (starttime ~ '^([01][0-9]|2[0-3]):[0-5][0-9]$'),
    endday date NOT NULL,
    endtime text NOT NULL CHECK (endtime ~ '^([01][0-9]|2[0-3]):[0-5][0-9]$'),
    version integer NOT NULL DEFAULT 1,
    PRIMARY KEY (market,day,slot),
    FOREIGN KEY (market,day) REFERENCES manager_ops_calendar(market,day),
    CHECK ((startday,starttime)<(endday,endtime))
);
CREATE INDEX IF NOT EXISTS manager_ops_session_start ON manager_ops_session(market,startday,starttime);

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
