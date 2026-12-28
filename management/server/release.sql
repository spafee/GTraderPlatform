-- A batch is tied to a specific prepared image. Only an untouched rejection
-- permits a new application. Every attempted delivery retains its unique key.
CREATE TABLE IF NOT EXISTS manager_release_requests (
 id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
 day date NOT NULL REFERENCES manager_platform(day),
 evidence jsonb NOT NULL,
 state text NOT NULL DEFAULT 'pending' CHECK (state IN ('pending','approved','declined','unknown','confirmed','rejected','conflict')),
 requested_by text NOT NULL, requested_at timestamptz NOT NULL DEFAULT clock_timestamp(), reason text NOT NULL,
 reviewer text NOT NULL DEFAULT '', reviewed_at timestamptz, review_note text NOT NULL DEFAULT '',
 submitted_by text NOT NULL DEFAULT '', submitted_at timestamptz,
 CHECK (reviewer<>requested_by AND (submitted_by='' OR submitted_by<>reviewer)),
 CHECK ((state IN ('pending','approved','declined'))=(submitted_at IS NULL)),
 CHECK ((state='pending')=(reviewed_at IS NULL))
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_one_release ON manager_release_requests(day) WHERE state<>'declined';
CREATE TABLE IF NOT EXISTS manager_release_statements (
 day date PRIMARY KEY REFERENCES manager_platform(day), market text NOT NULL CHECK(market='SIMX'),account_id text NOT NULL CHECK(account_id='8001012'),
 generation bigint NOT NULL,cutoff bigint NOT NULL,receipt text UNIQUE NOT NULL,confirmed_at timestamptz NOT NULL DEFAULT clock_timestamp(), revision bigint NOT NULL, currency text NOT NULL CHECK(currency='USD'),
 opening bigint NOT NULL, equity bigint NOT NULL, available bigint NOT NULL, margin bigint NOT NULL, fee bigint NOT NULL, contract text NOT NULL, lots bigint NOT NULL, price_ticks bigint NOT NULL, body jsonb NOT NULL,
 CHECK(opening-fee=equity AND equity-margin=available AND available>=0 AND receipt<>'0' AND lots>0 AND price_ticks>0)
);
CREATE OR REPLACE FUNCTION manager_statement_immutable() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN RAISE EXCEPTION 'An offline statement is immutable'; END $$;
CREATE OR REPLACE TRIGGER manager_statement_seal BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_release_statements
FOR EACH STATEMENT EXECUTE FUNCTION manager_statement_immutable();
