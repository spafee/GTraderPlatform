-- Platform dispatch stays frozen. Only explicit simulator actions create targets.
CREATE TABLE IF NOT EXISTS manager_risk_cases (
    id bigserial PRIMARY KEY,
    source text NOT NULL CHECK (source IN ('simulation','platform')),
    day date NOT NULL,
    scope text NOT NULL CHECK (scope IN ('account','group','family')),
    target text NOT NULL,
    currency text NOT NULL,
    kind text NOT NULL,
    metric text NOT NULL,
    threshold text NOT NULL,
    version integer NOT NULL,
    contract text NOT NULL,
    side text NOT NULL,
    lots integer NOT NULL,
    observation jsonb NOT NULL,
    revision text NOT NULL,
    proposer text NOT NULL,
    reason text NOT NULL,
    proposed_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    state text NOT NULL DEFAULT 'pending' CHECK (state IN ('pending','approved','rejected')),
    reviewer text NOT NULL DEFAULT '',
    decision_reason text NOT NULL DEFAULT '',
    reviewed_at timestamptz,
    publish_status text NOT NULL DEFAULT 'frozen' CHECK (publish_status='frozen'),
    receipt_status text NOT NULL DEFAULT 'unavailable' CHECK (receipt_status='unavailable'),
    CHECK (reviewer<>proposer),
    CHECK ((state='pending')=(reviewed_at IS NULL))
);
CREATE INDEX IF NOT EXISTS manager_risk_history ON manager_risk_cases(source,day,scope,target,currency,id DESC);
CREATE UNIQUE INDEX IF NOT EXISTS manager_risk_pending ON manager_risk_cases(source,day,scope,target,currency,kind,metric,contract,side) WHERE state='pending';
CREATE UNIQUE INDEX IF NOT EXISTS manager_risk_versions ON manager_risk_cases(source,day,scope,target,currency,metric,version) WHERE kind='limit' AND state='approved';

-- Independent, explicitly synthetic intraday P&L marks. Never interpolate
-- a curve from current balances, fills, or daily closing data.
CREATE TABLE IF NOT EXISTS manager_risk_marks (
    source text NOT NULL CHECK(source='simulation'),
    day date NOT NULL,
    account_id text NOT NULL,
    currency text NOT NULL,
    cutoff bigint NOT NULL,
    observed_at timestamptz NOT NULL,
    pnl numeric NOT NULL,
    PRIMARY KEY (source,day,account_id,currency,cutoff,observed_at),
    FOREIGN KEY (source,day,account_id) REFERENCES manager_trade_cuts(source,day,account_id)
);

-- Only explicit desk actions are executable, and only by the private
-- simulator. No platform instruction or counter outbox is created here.
ALTER TABLE manager_risk_cases ADD COLUMN IF NOT EXISTS restore_id bigint REFERENCES manager_risk_cases(id);
CREATE TABLE IF NOT EXISTS manager_desk_risk_targets(
 command bigint NOT NULL REFERENCES manager_risk_cases(id),
 account_id text NOT NULL REFERENCES manager_accounts(id),
 day date NOT NULL, currency text NOT NULL,
 action text NOT NULL CHECK(action IN ('deskPause','deskCloseOnly','deskNoBuy','deskNoSell','deskResume')),
 restores bigint,
 PRIMARY KEY(command,account_id),
 FOREIGN KEY(restores,account_id) REFERENCES manager_desk_risk_targets(command,account_id),
 UNIQUE(restores,account_id),
 CHECK((action='deskResume')=(restores IS NOT NULL))
);
CREATE INDEX IF NOT EXISTS manager_desk_risk_lookup ON manager_desk_risk_targets(day,currency,account_id,command);
CREATE TABLE IF NOT EXISTS manager_desk_risk_checks(
 command bigint NOT NULL, account_id text NOT NULL,
 epoch text NOT NULL REFERENCES manager_trader_desks(epoch),
 trader text NOT NULL, request text NOT NULL, line integer NOT NULL CHECK(line>0),
 result text NOT NULL CHECK(result IN ('blocked','checked','restored')),
 recorded_at timestamptz NOT NULL DEFAULT clock_timestamp(),
 PRIMARY KEY(command,account_id),
 FOREIGN KEY(command,account_id) REFERENCES manager_desk_risk_targets(command,account_id)
);
CREATE OR REPLACE TRIGGER manager_desk_risk_targets_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_desk_risk_targets
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();
CREATE OR REPLACE TRIGGER manager_desk_risk_checks_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_desk_risk_checks
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger();

-- Never reinterpret an existing observation-only limit as an admission rule.
ALTER TABLE manager_desk_risk_targets ADD COLUMN IF NOT EXISTS loss_threshold text;
ALTER TABLE manager_desk_risk_targets DROP CONSTRAINT IF EXISTS manager_desk_risk_targets_action_check;
ALTER TABLE manager_desk_risk_targets ADD CONSTRAINT manager_desk_risk_targets_action_check CHECK (
 (action IN ('deskPause','deskCloseOnly','deskNoBuy','deskNoSell','deskResume') AND loss_threshold IS NULL)
 OR (action='deskLoss' AND loss_threshold IS NOT NULL AND loss_threshold::numeric > 0)
);

-- Version 18. Older checks only recorded the individual rule, not the
-- overall order decision. Leave those fields unknown on upgrade.
ALTER TABLE manager_desk_risk_checks
 ADD COLUMN IF NOT EXISTS outcome text CHECK(outcome IN ('admitted','rejected','observed')),
 ADD COLUMN IF NOT EXISTS admission_reason text;
