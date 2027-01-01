-- The current management version is applied only to operational monitoring.
-- Reviewed trading-related versions remain exportable offline proposals.
CREATE TABLE IF NOT EXISTS manager_policy_versions (
    id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    domain text NOT NULL CHECK (domain IN ('management','trading','risk','settlement','connections')),
    version bigint NOT NULL CHECK (version>0),
    previous bigint NOT NULL CHECK (previous>=0 AND previous<version),
    source bigint NOT NULL DEFAULT 0 CHECK (source>=0 AND source<version),
    action text NOT NULL CHECK (action IN ('publish','rollback')),
    config jsonb NOT NULL,
    before_config jsonb NOT NULL,
    proposer text NOT NULL,
    proposed_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    reason text NOT NULL,
    state text NOT NULL DEFAULT 'pending' CHECK (state IN ('pending','approved','rejected')),
    reviewer text NOT NULL DEFAULT '' CHECK(reviewer<>proposer),
    reviewed_at timestamptz,
    decision_reason text NOT NULL DEFAULT '',
    effect text NOT NULL DEFAULT 'pending' CHECK(
        (effect='active' AND domain='management' OR effect='offline' AND domain<>'management' OR effect='archived') AND state='approved'
        OR effect=state AND state IN ('pending','rejected')
    ),
    CHECK ((state='pending')=(reviewed_at IS NULL)),
    CHECK ((state='pending')=(reviewer='')),
    UNIQUE(domain,version)
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_policy_single_pending ON manager_policy_versions(domain) WHERE state='pending';
CREATE UNIQUE INDEX IF NOT EXISTS manager_policy_single_head ON manager_policy_versions(domain) WHERE effect IN ('active','offline');

-- A review can decide the submitted proposal once. Superseding a reviewed
-- version only archives its effect, preserving the original decision.
CREATE OR REPLACE FUNCTION manager_preserve_policy() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP='UPDATE' AND (
        OLD.state='pending' AND NEW.state IN ('approved','rejected')
          AND ROW(OLD.id,OLD.domain,OLD.version,OLD.previous,OLD.source,OLD.action,OLD.config,OLD.before_config,OLD.proposer,OLD.proposed_at,OLD.reason)
          IS NOT DISTINCT FROM ROW(NEW.id,NEW.domain,NEW.version,NEW.previous,NEW.source,NEW.action,NEW.config,NEW.before_config,NEW.proposer,NEW.proposed_at,NEW.reason)
        OR OLD.effect IN ('active','offline') AND NEW.effect='archived' AND (to_jsonb(OLD)-'effect')=(to_jsonb(NEW)-'effect')
    ) THEN RETURN NEW; END IF;
    RAISE EXCEPTION 'policy version is immutable';
END $$;
CREATE OR REPLACE TRIGGER manager_policy_guards BEFORE UPDATE OR DELETE ON manager_policy_versions
FOR EACH ROW EXECUTE FUNCTION manager_preserve_policy();

-- Upgrade v23 in place: preserve identity sequence, version references and
-- pending reviews. Old records are exclusively order-size limits.
DO $$
BEGIN
 IF EXISTS(SELECT FROM pg_tables WHERE schemaname=current_schema() AND tablename='manager_market_lot_policy') THEN
  ALTER TABLE manager_market_lot_policy RENAME TO manager_market_rules;
  ALTER TABLE manager_market_rules RENAME COLUMN lots TO amount;
  ALTER TABLE manager_market_rules ALTER COLUMN amount TYPE numeric, ALTER COLUMN prior TYPE numeric,
   ADD COLUMN setting text NOT NULL DEFAULT 'maxLots';
  DROP INDEX manager_market_lot_pending;
  DROP INDEX manager_market_lot_active;
  ALTER TABLE manager_market_rules ALTER COLUMN setting DROP DEFAULT;
 END IF;
END $$;
CREATE TABLE IF NOT EXISTS manager_market_rules(
 id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
 market text NOT NULL REFERENCES manager_ops_exchange(code), setting text NOT NULL,
 day date NOT NULL, draft integer NOT NULL CHECK(draft>=0),
 base bigint NOT NULL CHECK(base>=0),
 prior numeric NOT NULL CHECK(prior BETWEEN 0 AND 999999999),
 amount numeric NOT NULL CHECK(amount BETWEEN 0 AND 999999999),
 applicant text NOT NULL, reason text NOT NULL, submitted_at timestamptz NOT NULL DEFAULT now(),
 state text NOT NULL DEFAULT 'pending' CHECK(state IN ('pending','approved','rejected')),
 reviewer text NOT NULL DEFAULT '', note text NOT NULL DEFAULT '', reviewed_at timestamptz,
 CHECK(applicant<>reviewer),CHECK(amount<>prior),CHECK(draft=0 OR amount>0)
);
DO $$
BEGIN
 IF NOT EXISTS (SELECT FROM pg_constraint WHERE conrelid='manager_market_rules'::regclass AND conname='manager_market_rule_units') THEN
  ALTER TABLE manager_market_rules ADD CONSTRAINT manager_market_rule_units CHECK(
   (setting='maxLots' AND amount=trunc(amount) AND prior=trunc(prior)) OR
   (setting='riskAlert' AND amount<=100 AND prior<=100 AND amount=trunc(amount,8) AND prior=trunc(prior,8)));
 END IF;
END $$;
CREATE UNIQUE INDEX IF NOT EXISTS manager_market_rules_pending ON manager_market_rules(market,setting) WHERE state='pending';
CREATE INDEX IF NOT EXISTS manager_market_rules_active ON manager_market_rules(setting,market,day DESC,id DESC) WHERE state='approved';
