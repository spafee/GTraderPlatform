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

-- A decision is scoped to one market and effective trading day. Retain the
-- actual prior cap for reviewed rollback even after its draft is edited.
CREATE TABLE IF NOT EXISTS manager_market_lot_policy(
 id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
 market text NOT NULL REFERENCES manager_ops_exchange(code),
 day date NOT NULL, draft integer NOT NULL CHECK(draft>=0),
 base bigint NOT NULL CHECK(base>=0),
 prior integer NOT NULL CHECK(prior BETWEEN 0 AND 999999999),
 lots integer NOT NULL CHECK(lots BETWEEN 0 AND 999999999),
 applicant text NOT NULL, reason text NOT NULL, submitted_at timestamptz NOT NULL DEFAULT now(),
 state text NOT NULL DEFAULT 'pending' CHECK(state IN ('pending','approved','rejected')),
 reviewer text NOT NULL DEFAULT '', note text NOT NULL DEFAULT '', reviewed_at timestamptz,
 CHECK(applicant<>reviewer),CHECK(lots<>prior),CHECK(draft=0 OR lots>0)
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_market_lot_pending ON manager_market_lot_policy(market) WHERE state='pending';
CREATE INDEX IF NOT EXISTS manager_market_lot_active ON manager_market_lot_policy(market,day DESC,id DESC) WHERE state='approved';
