-- Only the offline application's own holds and postings belong in this book.
-- A missing foreign-currency row is not a zero balance.
CREATE TABLE IF NOT EXISTS manager_fund_balances (
    account_id text NOT NULL REFERENCES manager_accounts(id),
    currency text NOT NULL REFERENCES manager_ops_currency(code),
    day date NOT NULL,
    opening_balance numeric,
    prev_equity numeric,
    balance numeric NOT NULL,
    equity numeric NOT NULL,
    margin numeric NOT NULL DEFAULT 0,
    frozen_margin numeric NOT NULL DEFAULT 0 CHECK (frozen_margin>=0),
    frozen_fee numeric NOT NULL DEFAULT 0 CHECK (frozen_fee>=0),
    held numeric NOT NULL DEFAULT 0 CHECK (held>=0),
    available numeric GENERATED ALWAYS AS (equity-margin-frozen_margin-frozen_fee-held) STORED,
    fee numeric NOT NULL DEFAULT 0,
    realized numeric,
    unrealized numeric,
    pnl numeric NOT NULL DEFAULT 0,
    version bigint NOT NULL DEFAULT 1,
    updated_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    PRIMARY KEY (account_id,currency)
);

CREATE TABLE IF NOT EXISTS manager_fund_requests (
    id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    client_id text NOT NULL UNIQUE,
    input_key text NOT NULL,
    day date NOT NULL,
    kind text NOT NULL CHECK (kind IN ('deposit','withdraw','transfer','allocation','convert','adjust','fee','correction','reversal')),
    account_id text NOT NULL REFERENCES manager_accounts(id),
    currency text NOT NULL REFERENCES manager_ops_currency(code),
    amount numeric NOT NULL CHECK (amount<>0),
    peer_id text NOT NULL DEFAULT '',
    peer_currency text NOT NULL DEFAULT '',
    peer_amount numeric NOT NULL DEFAULT 0,
    original_id bigint REFERENCES manager_fund_requests(id),
    state text NOT NULL DEFAULT 'pending' CHECK (state IN ('pending','approved','rejected')),
    reason text NOT NULL,
    applicant text NOT NULL,
    submitted_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    reviewer text NOT NULL DEFAULT '',
    review_note text NOT NULL DEFAULT '',
    reviewed_at timestamptz,
    fx_rate numeric,
    fx_version bigint,
    plan jsonb NOT NULL,
    CHECK ((kind='reversal')=(original_id IS NOT NULL)),
    CHECK ((peer_id='')=(peer_currency='') AND (peer_id='')=(peer_amount=0)),
    CHECK ((state='pending' AND reviewed_at IS NULL AND reviewer='') OR
           (state<>'pending' AND reviewed_at IS NOT NULL AND reviewer<>'' AND reviewer<>applicant))
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_fund_one_reversal ON manager_fund_requests(original_id)
    WHERE original_id IS NOT NULL AND state<>'rejected';
CREATE INDEX IF NOT EXISTS manager_fund_account_requests ON manager_fund_requests(account_id,id DESC);
CREATE INDEX IF NOT EXISTS manager_fund_peer_requests ON manager_fund_requests(peer_id,id DESC) WHERE peer_id<>'';

CREATE TABLE IF NOT EXISTS manager_fund_ledger (
    id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    request_id bigint NOT NULL REFERENCES manager_fund_requests(id),
    day date NOT NULL,
    at timestamptz NOT NULL DEFAULT clock_timestamp(),
    kind text NOT NULL,
    event text NOT NULL CHECK (event IN ('hold','release','post')),
    account_id text NOT NULL,
    currency text NOT NULL,
    peer_id text NOT NULL,
    peer_currency text NOT NULL,
    delta numeric NOT NULL,
    held_delta numeric NOT NULL,
    fee_delta numeric NOT NULL,
    balance_before numeric NOT NULL,
    balance_after numeric NOT NULL,
    equity_before numeric NOT NULL,
    equity_after numeric NOT NULL,
    held_before numeric NOT NULL,
    held_after numeric NOT NULL,
    available_before numeric NOT NULL,
    available_after numeric NOT NULL,
    actor text NOT NULL,
    UNIQUE(request_id,account_id,currency,event),
    FOREIGN KEY(account_id,currency) REFERENCES manager_fund_balances(account_id,currency),
    CHECK(balance_after-balance_before=delta AND equity_after-equity_before=delta
      AND held_after-held_before=held_delta AND available_after-available_before=delta-held_delta),
    CHECK((event='hold' AND delta=0 AND held_delta>0 AND fee_delta=0)
       OR (event='release' AND delta=0 AND held_delta<0 AND fee_delta=0)
       OR (event='post' AND delta<>0 AND held_delta=least(0,delta)))
);
CREATE INDEX IF NOT EXISTS manager_fund_ledger_scope ON manager_fund_ledger(account_id,day,id DESC);
CREATE OR REPLACE FUNCTION manager_preserve_ledger() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'posted fund entries are immutable';
END $$;
CREATE OR REPLACE TRIGGER manager_fund_ledger_append_only BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_fund_ledger
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();

-- Explicit synthetic CNY breakdowns for the original twelve fixtures. Other
-- migrated accounts have no invented P&L split or previous-day equity.
WITH example(account_id,realized,unrealized) AS (VALUES
   ('8001001',30000.00,8560.23),('8001002',20000.00,6780.80),('8001003',-6000.00,-2540.00),
   ('8001004',22000.00,-796.50),('8001005',10000.00,8260.00),('8001006',5500.00,1930.28),
   ('8001007',7500.00,2303.87),('8001008',-2500.00,-717.50),('8001009',3000.00,1275.42),
   ('8001010',1000.00,328.70),('8001011',500.00,170.20),('8001012',0.00,0.00)
)
INSERT INTO manager_fund_balances(account_id,currency,day,opening_balance,prev_equity,balance,equity,margin,
    frozen_margin,frozen_fee,held,fee,realized,unrealized,pnl,updated_at)
SELECT a.id,'CNY',DATE '2026-12-25',h.equity,h.equity,a.equity-coalesce(e.unrealized,0),a.equity,a.margin,
       a.frozen_margin,a.frozen_fee,a.held,a.fee,e.realized,e.unrealized,a.pnl,TIMESTAMPTZ '2026-12-25 15:00:00+08'
FROM manager_accounts a LEFT JOIN example e ON e.account_id=a.id
LEFT JOIN manager_history h ON h.account_id=a.id AND h.trade_day=DATE '2026-12-24'
WHERE NOT EXISTS (SELECT FROM manager_fund_balances b WHERE b.account_id=a.id AND b.currency='CNY')
ON CONFLICT DO NOTHING;
INSERT INTO manager_fund_balances(account_id,currency,day,opening_balance,prev_equity,balance,equity,
    realized,unrealized,updated_at)
VALUES ('8001001','USD','2026-12-25',1000.00,1000.00,1000.00,1000.00,0.00,0.00,TIMESTAMPTZ '2026-12-25 15:00:00+08')
ON CONFLICT DO NOTHING;

-- New accounts begin with a CNY ledger only. A single statement also handles
-- bulk account creation. Never reinitialize an existing account on restart.
CREATE OR REPLACE FUNCTION manager_open_cny_book() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    INSERT INTO manager_fund_balances(account_id,currency,day,opening_balance,balance,equity,margin,
        frozen_margin,frozen_fee,held,fee,pnl)
    SELECT id,'CNY',DATE '2026-12-25',0.00,equity,equity,margin,frozen_margin,frozen_fee,held,fee,pnl
    FROM new_accounts;
    RETURN NULL;
END $$;
CREATE OR REPLACE TRIGGER manager_fund_open AFTER INSERT ON manager_accounts
REFERENCING NEW TABLE AS new_accounts FOR EACH STATEMENT EXECUTE FUNCTION manager_open_cny_book();
