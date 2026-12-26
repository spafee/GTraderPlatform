-- Legacy simulator owners consumed the entire account. Reserve their mode
-- before permitting a separate, explicitly budgeted set of streams.
CREATE TABLE IF NOT EXISTS manager_book_modes(
 account_id text PRIMARY KEY REFERENCES manager_accounts(id),
 portfolio boolean NOT NULL
);
INSERT INTO manager_book_modes(account_id,portfolio)
 SELECT DISTINCT account_id,false FROM manager_daily_owners ON CONFLICT DO NOTHING;
CREATE TABLE IF NOT EXISTS manager_portfolio_funds(
 account_id text NOT NULL, currency text NOT NULL,
 digits smallint NOT NULL CHECK (digits BETWEEN 0 AND 8),
 ceiling numeric NOT NULL, reserved numeric NOT NULL CHECK(reserved>0 AND reserved<=ceiling),
 PRIMARY KEY(account_id,currency),
 FOREIGN KEY(account_id,currency) REFERENCES manager_fund_balances(account_id,currency)
);
-- Reserve PF-<integer> as an internal stream name only. No venue data,
-- calendars or mutable rate records are manufactured for a stream.
DO $$
BEGIN
 IF NOT EXISTS(SELECT FROM pg_constraint WHERE conrelid='manager_ops_exchange'::regclass
               AND conname='manager_exchange_stream_namespace') THEN
   ALTER TABLE manager_ops_exchange ADD CONSTRAINT manager_exchange_stream_namespace
   CHECK(code !~ '^PF-[1-9][0-9]*$') NOT VALID;
 END IF;
END $$;
CREATE SEQUENCE IF NOT EXISTS manager_portfolio_seq;
CREATE TABLE IF NOT EXISTS manager_portfolio(
 stream text PRIMARY KEY DEFAULT ('PF-'||nextval('manager_portfolio_seq')::text),
 market text NOT NULL REFERENCES manager_ops_exchange(code),
 account_id text NOT NULL, contract text NOT NULL REFERENCES manager_ops_contract(code),
 product text NOT NULL REFERENCES manager_ops_product(code),
 currency text NOT NULL, allocation numeric NOT NULL CHECK(allocation>0),
 creator text NOT NULL, reason text NOT NULL, created_at timestamptz NOT NULL DEFAULT clock_timestamp(),
 UNIQUE(account_id,contract), UNIQUE(stream,account_id,contract),
 FOREIGN KEY(account_id,currency) REFERENCES manager_portfolio_funds(account_id,currency)
);
CREATE INDEX IF NOT EXISTS manager_portfolio_selection ON manager_portfolio(market,product,contract,account_id);
CREATE OR REPLACE TRIGGER manager_portfolio_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_portfolio
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
ALTER TABLE manager_daily_owners ADD COLUMN IF NOT EXISTS stream text;
CREATE UNIQUE INDEX IF NOT EXISTS manager_legacy_owner ON manager_daily_owners(account_id) WHERE stream IS NULL;
ALTER TABLE manager_daily_owners DROP CONSTRAINT IF EXISTS manager_daily_owners_account_id_key;
DO $$
BEGIN
 IF NOT EXISTS(SELECT FROM pg_constraint WHERE conrelid='manager_daily_owners'::regclass
               AND conname='manager_owner_stream') THEN
   ALTER TABLE manager_daily_owners ADD CONSTRAINT manager_owner_stream
    FOREIGN KEY(stream,account_id,contract) REFERENCES manager_portfolio(stream,account_id,contract),
    ADD CHECK(stream IS NULL OR stream=market);
 END IF;
END $$;
