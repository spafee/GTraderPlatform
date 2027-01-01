-- No network access. A reference is a local configuration key, never a login secret.
CREATE TABLE IF NOT EXISTS manager_counter_accounts(
 code text PRIMARY KEY, vendor text NOT NULL CHECK(vendor IN ('CTP','TAP')),
 broker text NOT NULL, login text NOT NULL, external text NOT NULL,
 name text NOT NULL, trade text NOT NULL, quote text NOT NULL, credential text NOT NULL,
 enabled boolean NOT NULL, version bigint NOT NULL DEFAULT 1,
 UNIQUE(vendor,broker,external)
);
CREATE TABLE IF NOT EXISTS manager_family_policy(
 master text PRIMARY KEY REFERENCES manager_accounts(id),
 direct boolean NOT NULL
);
CREATE TABLE IF NOT EXISTS manager_account_routes(
 master text REFERENCES manager_family_policy(master),
 market text REFERENCES manager_ops_exchange(code),
 counter text NOT NULL REFERENCES manager_counter_accounts(code),
 PRIMARY KEY(master,market)
);
CREATE INDEX IF NOT EXISTS manager_account_routes_counter ON manager_account_routes(counter);
-- A checked batch supplies an identity, never login privileges or a balance to post.
CREATE TABLE IF NOT EXISTS manager_trade_links(
 run text NOT NULL, original text NOT NULL, account_id text NOT NULL REFERENCES manager_accounts(id),
 PRIMARY KEY(run,original), UNIQUE(run,account_id)
);
CREATE OR REPLACE VIEW manager_counter_members AS
 SELECT DISTINCT r.counter,a.id,a.version,r.master
 FROM manager_account_routes r JOIN manager_accounts a ON coalesce(a.parent_id,a.id)=r.master
 WHERE a.status<>'已销户';

CREATE TABLE IF NOT EXISTS manager_counter_statements(
 id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
 counter text NOT NULL REFERENCES manager_counter_accounts(code), day date NOT NULL,
 basis jsonb NOT NULL, details jsonb, totals jsonb NOT NULL, splits jsonb NOT NULL,
 author text NOT NULL, reason text NOT NULL, created_at timestamptz DEFAULT now()
);
CREATE INDEX IF NOT EXISTS manager_counter_day ON manager_counter_statements(counter,day,id DESC);
CREATE OR REPLACE TRIGGER manager_counter_statements_guard BEFORE UPDATE OR DELETE OR TRUNCATE
 ON manager_counter_statements FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();

-- Membership, every internal book version and each currency's cutoff are prerequisites.
CREATE OR REPLACE VIEW manager_counter_basis AS
 SELECT c.code, jsonb_build_object('version',c.version,'members',
 (SELECT jsonb_agg(jsonb_build_object('account',m.id,'master',m.master,'version',m.version,
 'currency',b.currency,'day',b.day,'balanceVersion',b.version,
 'cut',to_char(b.updated_at AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"'))
 ORDER BY m.id,b.currency)
 FROM manager_counter_members m LEFT JOIN manager_fund_balances b ON b.account_id=m.id WHERE m.counter=c.code)) AS basis
 FROM manager_counter_accounts c WHERE enabled;

CREATE OR REPLACE VIEW manager_counter_current AS
 SELECT m.id AS account_id,m.counter,s.day,s.id,s.splits,s.author
 FROM manager_counter_members m JOIN manager_counter_basis c ON c.code=m.counter
 JOIN LATERAL (SELECT * FROM manager_counter_statements f WHERE f.counter=c.code
 ORDER BY f.id DESC LIMIT 1) s ON s.basis=c.basis;

-- Historical ownership is fixed at admission. No backfill from today's routes.
CREATE TABLE IF NOT EXISTS manager_close_routes(
 stream text PRIMARY KEY REFERENCES manager_portfolio(stream),
 master text NOT NULL REFERENCES manager_accounts(id), counter text NOT NULL REFERENCES manager_counter_accounts(code),
 vendor text NOT NULL, broker text NOT NULL, external text NOT NULL
);
CREATE TABLE IF NOT EXISTS manager_close_checks(
 id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
 day date NOT NULL,counter text NOT NULL REFERENCES manager_counter_accounts(code),
 previous text NOT NULL, snapshot text NOT NULL, evidence jsonb NOT NULL,
 author text NOT NULL, reviewer text NOT NULL, reason text NOT NULL, created_at timestamptz NOT NULL DEFAULT now(),
 UNIQUE(day,counter,previous), CHECK(author<>reviewer)
);
CREATE INDEX IF NOT EXISTS manager_close_latest ON manager_close_checks(day,counter,id DESC);
CREATE OR REPLACE TRIGGER manager_close_route_guard BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_close_routes
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
CREATE OR REPLACE TRIGGER manager_close_check_guard BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_close_checks
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
