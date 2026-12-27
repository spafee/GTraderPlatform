-- This table contains management opinions. There is deliberately no command
-- outbox, executable instruction, counter acknowledgment or release transition.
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
