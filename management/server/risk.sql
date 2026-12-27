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
INSERT INTO manager_risk_marks(source,day,account_id,currency,cutoff,observed_at,pnl)
SELECT c.source,c.day,c.account_id,'CNY',c.cutoff,(c.day+m.t) AT TIME ZONE 'Asia/Shanghai',m.pnl
FROM manager_trade_cuts c CROSS JOIN (VALUES
    (TIME '09:00',0.00),(TIME '10:00',12000.00),(TIME '11:00',-8000.00),
    (TIME '13:00',18000.00),(TIME '14:00',9500.00),(TIME '15:00',38560.23)
) m(t,pnl)
WHERE c.source='simulation' AND c.day=DATE '2026-12-25' AND c.account_id='8001001'
  AND c.cutoff=1000 AND c.as_of=TIMESTAMPTZ '2026-12-25 15:00:00+08'
ON CONFLICT DO NOTHING;
