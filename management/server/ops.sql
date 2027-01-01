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

-- A product may narrow one exchange slot. No row means inheritance.
CREATE UNIQUE INDEX IF NOT EXISTS manager_ops_product_market_code ON manager_ops_product(market,code);
CREATE TABLE IF NOT EXISTS manager_ops_productsession (
 market text NOT NULL, product text NOT NULL, day date NOT NULL, slot text NOT NULL,
 arrangement text NOT NULL CHECK(arrangement IN ('inherit','closed','window')),
 openat text NOT NULL, closeat text NOT NULL,
 version integer NOT NULL DEFAULT 1,
 PRIMARY KEY(market,product,day,slot),
 FOREIGN KEY(market,product) REFERENCES manager_ops_product(market,code),
 FOREIGN KEY(market,day,slot) REFERENCES manager_ops_session(market,day,slot),
 CHECK(CASE WHEN arrangement='window' THEN
    char_length(openat)=16 AND char_length(closeat)=16 AND openat<closeat
    ELSE openat='' AND closeat='' END)
);
CREATE INDEX IF NOT EXISTS manager_productsession_parent ON manager_ops_productsession(market,day,slot);

-- Templates only. Historical and active contracts keep their explicit values.
CREATE TABLE IF NOT EXISTS manager_ops_productspec (
 product text PRIMARY KEY REFERENCES manager_ops_product(code),
 multiplier integer NOT NULL CHECK (multiplier > 0),
 tick numeric NOT NULL CHECK (tick > 0),
 tradeunit text NOT NULL CHECK (length(btrim(tradeunit)) BETWEEN 1 AND 40),
 version integer NOT NULL DEFAULT 1
);

-- Nullable for existing contracts. Do not invent a last trading date from
-- expiry: the two dates have distinct meanings for settlement.
ALTER TABLE manager_ops_contract ADD COLUMN IF NOT EXISTS lasttrade date
 CHECK(lasttrade IS NULL OR lasttrade <= expires);

-- The settlement readers retain their published table. Editor versions and
-- published versions advance independently, including after a rejection.
CREATE TABLE IF NOT EXISTS manager_ops_priceinput (
 contract text NOT NULL REFERENCES manager_ops_contract(code),
 day date NOT NULL, prevclose numeric NOT NULL CHECK(prevclose>0),
 prevsettle numeric NOT NULL CHECK(prevsettle>0), settlement numeric NOT NULL CHECK(settlement>0),
 version integer NOT NULL DEFAULT 1, PRIMARY KEY(contract,day)
);
CREATE TABLE IF NOT EXISTS manager_price_reviews (
 id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
 contract text NOT NULL, day date NOT NULL, draft integer NOT NULL, base integer NOT NULL,
 prevclose numeric NOT NULL, prevsettle numeric NOT NULL, settlement numeric NOT NULL,
 applicant text NOT NULL, reason text NOT NULL, submitted_at timestamptz NOT NULL DEFAULT now(),
 state text NOT NULL DEFAULT 'pending' CHECK(state IN ('pending','approved','rejected','stale')),
 reviewer text NOT NULL DEFAULT '', note text NOT NULL DEFAULT '', reviewed_at timestamptz,
 CHECK(applicant<>reviewer), UNIQUE(contract,day,draft),
 FOREIGN KEY(contract,day) REFERENCES manager_ops_priceinput(contract,day)
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_price_pending ON manager_price_reviews(contract,day) WHERE state='pending';
CREATE INDEX IF NOT EXISTS manager_price_queue ON manager_price_reviews(state,id DESC);
