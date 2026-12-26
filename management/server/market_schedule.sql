-- Dispatch is exclusively to the isolated local market simulator.
-- One baseline per market plus an optional override per trading day.
CREATE TABLE IF NOT EXISTS manager_market_versions (
    id bigserial PRIMARY KEY,
    market text NOT NULL, zone text NOT NULL,
    day date NOT NULL, next_day date NOT NULL CHECK(next_day>day),
    scope text NOT NULL CHECK(scope IN ('daily','special')),
    enabled boolean NOT NULL, plan jsonb NOT NULL, base text NOT NULL,
    state text NOT NULL CHECK(state IN ('pending','active','rejected','archived')),
    proposer text NOT NULL, reason text NOT NULL,
    reviewer text NOT NULL DEFAULT '' CHECK (reviewer<>proposer),
    decision_reason text NOT NULL DEFAULT '',
    created_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    reviewed_at timestamptz
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_market_daily
 ON manager_market_versions(market,state) WHERE scope='daily' AND state IN ('active','pending');
CREATE UNIQUE INDEX IF NOT EXISTS manager_market_special
 ON manager_market_versions(market,day,state) WHERE scope='special' AND state IN ('active','pending');

-- A frozen copy of the clocks, market dates, actors, receipt and per-step
-- outcomes. A new approval cannot rewrite any started run.
CREATE TABLE IF NOT EXISTS manager_market_runs (
    id bigserial PRIMARY KEY, market text NOT NULL, day date NOT NULL,
    version bigint NOT NULL REFERENCES manager_market_versions(id),
    data jsonb NOT NULL, closed boolean NOT NULL DEFAULT false,
    superseded boolean NOT NULL DEFAULT false
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_market_day ON manager_market_runs(market,day)
 WHERE NOT superseded;
CREATE INDEX IF NOT EXISTS manager_market_active ON manager_market_runs(market,day)
 WHERE NOT closed AND NOT superseded;
-- A committed intent is irreversible. Missing responses are only looked up.
CREATE TABLE IF NOT EXISTS manager_market_intents (
    run bigint NOT NULL REFERENCES manager_market_runs(id),
    step text NOT NULL CHECK(step IN ('cutoff','roll','settle','publish')),
    nonce uuid NOT NULL DEFAULT gen_random_uuid() UNIQUE,
    started_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    response jsonb, PRIMARY KEY(run,step)
);

-- Plans contain only the amounts visible to the approving operator.
-- Retain the exact approved rule versions and counter terms separately
-- from the mutable run so later edits can never reprice a running owner.
ALTER TABLE manager_market_versions ADD COLUMN IF NOT EXISTS binding jsonb;
ALTER TABLE manager_market_versions ADD COLUMN IF NOT EXISTS rates jsonb;
CREATE TABLE IF NOT EXISTS manager_daily_owners(
 market text PRIMARY KEY, account_id text NOT NULL UNIQUE REFERENCES manager_accounts(id),
 contract text NOT NULL REFERENCES manager_ops_contract(code)
);
CREATE TABLE IF NOT EXISTS manager_daily_terms(
 run bigint PRIMARY KEY REFERENCES manager_market_runs(id),
 market text NOT NULL REFERENCES manager_daily_owners(market),
 day date NOT NULL, following date NOT NULL CHECK(following>day),
 basis jsonb NOT NULL, UNIQUE(market,day), UNIQUE(market,following)
);
CREATE TABLE IF NOT EXISTS manager_daily_closings(
 run bigint PRIMARY KEY REFERENCES manager_daily_terms(run),
 market text NOT NULL, day date NOT NULL, account_id text NOT NULL, contract text NOT NULL,
 currency text NOT NULL, rate_version text NOT NULL, statement jsonb NOT NULL, evidence text NOT NULL,
 receipt uuid UNIQUE NOT NULL REFERENCES manager_market_intents(nonce),
 confirmed_at timestamptz NOT NULL, UNIQUE(market,day)
);
CREATE OR REPLACE TRIGGER manager_daily_owners_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_daily_owners
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
CREATE OR REPLACE TRIGGER manager_daily_terms_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_daily_terms
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
CREATE OR REPLACE TRIGGER manager_daily_closings_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_daily_closings
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
