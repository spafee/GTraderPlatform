-- Requests and their state are mutable, their proposed inputs, claims, and
-- confirmed effects are append-only. No original settlement is replaced.
CREATE TABLE IF NOT EXISTS manager_revision_jobs(
 id bigserial PRIMARY KEY, market text NOT NULL REFERENCES manager_daily_owners(market),
 state text NOT NULL CHECK(state IN ('computing','preview','pending','approved','queued','running','applied','failed','rejected','cancelled','frozen','stale')),
 data jsonb NOT NULL, changed_at timestamptz NOT NULL DEFAULT clock_timestamp(),
 due timestamptz
);
CREATE INDEX IF NOT EXISTS manager_revision_queue ON manager_revision_jobs(state,id);
CREATE INDEX IF NOT EXISTS manager_revision_history ON manager_revision_jobs(market,id DESC);
CREATE UNIQUE INDEX IF NOT EXISTS manager_revision_in_progress ON manager_revision_jobs(market)
 WHERE state IN ('pending','approved','queued','running','frozen');
CREATE TABLE IF NOT EXISTS manager_revision_plans(
 job bigint PRIMARY KEY REFERENCES manager_revision_jobs(id), payload jsonb NOT NULL
);
CREATE TABLE IF NOT EXISTS manager_revision_intents(
 job bigint PRIMARY KEY REFERENCES manager_revision_plans(job), nonce uuid NOT NULL UNIQUE DEFAULT gen_random_uuid(),
 command jsonb NOT NULL, created_at timestamptz NOT NULL DEFAULT clock_timestamp()
);
CREATE TABLE IF NOT EXISTS manager_revision_receipts(
 job bigint PRIMARY KEY REFERENCES manager_revision_intents(job),
 market text NOT NULL, serial bigint NOT NULL CHECK(serial>0), UNIQUE(market,serial),
 nonce uuid NOT NULL UNIQUE REFERENCES manager_revision_intents(nonce), response jsonb NOT NULL
);
CREATE TABLE IF NOT EXISTS manager_revision_entries(
 job bigint NOT NULL REFERENCES manager_revision_receipts(job),
 run bigint NOT NULL REFERENCES manager_daily_terms(run),
 version bigint NOT NULL CHECK(version>1), card jsonb NOT NULL, statement jsonb NOT NULL, evidence text NOT NULL,
 PRIMARY KEY(run,version), UNIQUE(job,run)
);
CREATE OR REPLACE TRIGGER manager_revision_plans_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_revision_plans
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
CREATE OR REPLACE TRIGGER manager_revision_intents_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_revision_intents
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
CREATE OR REPLACE TRIGGER manager_revision_receipts_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_revision_receipts
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
CREATE OR REPLACE TRIGGER manager_revision_entries_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_revision_entries
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();

-- A prepared day is visible but cannot serve as carry until publication.
CREATE OR REPLACE VIEW manager_effective_days AS
 SELECT t.market,t.day,t.following,t.run, r.data AS original,
 coalesce(e.card,t.basis->'Current') AS card,
 coalesce(e.statement,c.statement,r.data->'statement') AS statement,
 coalesce(e.evidence,c.evidence,r.data->>'evidence') AS evidence,
 coalesce(e.version,1) AS version, coalesce(h.serial::text,'') AS revision,
 (c.run IS NOT NULL OR e.job IS NOT NULL) AS published
 FROM manager_daily_terms t JOIN manager_market_runs r ON r.id=t.run
 LEFT JOIN manager_daily_closings c ON c.run=t.run
 LEFT JOIN LATERAL (SELECT * FROM manager_revision_entries p WHERE p.run=t.run ORDER BY version DESC LIMIT 1) e ON true
 LEFT JOIN manager_revision_receipts h ON h.job=e.job
 WHERE r.data#>>'{steps,settle}'='done' AND NOT r.superseded;

-- Repeatable-read schedulers may have taken a snapshot just before waiting
-- on a market lock. A changed epoch forces them to abandon that selection.
CREATE TABLE IF NOT EXISTS manager_revision_epochs(
 market text PRIMARY KEY REFERENCES manager_daily_owners(market),
 epoch bigint NOT NULL DEFAULT 0
);
INSERT INTO manager_revision_epochs(market) SELECT market FROM manager_daily_owners ON CONFLICT DO NOTHING;
