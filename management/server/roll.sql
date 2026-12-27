-- An independent offline book only. No platform write, trading authority
-- or change to the management samples' common business day.
CREATE TABLE IF NOT EXISTS manager_roll_calendar (
    day date PRIMARY KEY,
    kind text NOT NULL CHECK (kind IN ('workday','holiday','special')),
    version bigint NOT NULL DEFAULT 1
);
INSERT INTO manager_roll_calendar(day,kind) VALUES
    ('2026-12-24','workday'),('2026-12-25','workday'),
    ('2026-12-26','holiday'),('2026-12-27','holiday'),('2026-12-28','workday')
ON CONFLICT DO NOTHING;

-- The independently supported contract has one confirmed parameter revision.
-- New revisions require an authoritative source, never a management draft.
CREATE TABLE IF NOT EXISTS manager_roll_parameters (
    revision bigint PRIMARY KEY CHECK (revision=11),
    effective date NOT NULL UNIQUE,
    contract text NOT NULL CHECK (contract='DEMO99'),
    currency text NOT NULL CHECK (currency='USD'),
    multiplier integer NOT NULL CHECK (multiplier=100),
    tick_cents integer NOT NULL CHECK (tick_cents=1)
);
INSERT INTO manager_roll_parameters VALUES(11,'2026-12-25','DEMO99','USD',100,1)
ON CONFLICT DO NOTHING;
CREATE TABLE IF NOT EXISTS manager_roll_state (
    market text PRIMARY KEY CHECK (market='SIMX'),
    day date NOT NULL REFERENCES manager_roll_calendar(day),
    account_id text NOT NULL CHECK (account_id='8001012'),
    revision bigint NOT NULL REFERENCES manager_roll_parameters(revision)
);
INSERT INTO manager_roll_state VALUES('SIMX','2026-12-25','8001012',11) ON CONFLICT DO NOTHING;

CREATE TABLE IF NOT EXISTS manager_roll_plans (
    id bigserial PRIMARY KEY,
    day date NOT NULL REFERENCES manager_release_statements(day),
    next_day date NOT NULL REFERENCES manager_roll_calendar(day) CHECK (next_day>day),
    basis jsonb NOT NULL,
    scheduled_at timestamptz,
    proposer text NOT NULL,
    proposed_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    reason text NOT NULL,
    reviewer text NOT NULL DEFAULT '' CHECK (reviewer<>proposer),
    reviewed_at timestamptz,
    decision_reason text NOT NULL DEFAULT '',
    state text NOT NULL DEFAULT 'pending' CHECK (state IN ('pending','scheduled','done','rejected','frozen')),
    executor text NOT NULL DEFAULT '',
    executed_at timestamptz,
    outcome text NOT NULL DEFAULT '',
    CHECK ((state='pending')=(reviewed_at IS NULL)),
    CHECK ((state IN ('done','frozen'))=(executed_at IS NOT NULL)),
    CHECK (state<>'scheduled' OR scheduled_at IS NOT NULL)
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_roll_active ON manager_roll_plans(day)
    WHERE state IN ('pending','scheduled','done');
CREATE INDEX IF NOT EXISTS manager_roll_due ON manager_roll_plans(scheduled_at)
    WHERE state='scheduled';

-- All money is integer USD cents. A position refers to the validated SIMX
-- buy-open only. The next day must prove continuity before it too may roll.
CREATE TABLE IF NOT EXISTS manager_roll_openings (
    day date PRIMARY KEY REFERENCES manager_roll_calendar(day),
    plan_id bigint UNIQUE NOT NULL REFERENCES manager_roll_plans(id),
    receipt text UNIQUE NOT NULL REFERENCES manager_release_statements(receipt),
    account_id text NOT NULL CHECK (account_id='8001012'),
    equity bigint NOT NULL, available bigint NOT NULL, margin bigint NOT NULL,
    currency text NOT NULL CHECK(currency='USD'),
    contract text NOT NULL CHECK(contract='DEMO99'),
    side text NOT NULL CHECK(side='long'),
    lots bigint NOT NULL CHECK(lots>0), price_ticks bigint NOT NULL CHECK(price_ticks>0),
    revision bigint NOT NULL REFERENCES manager_roll_parameters(revision),
    CHECK (equity=available+margin)
);
CREATE OR REPLACE FUNCTION manager_roll_preserve() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'offline opening snapshots and parameters are immutable';
END $$;
CREATE OR REPLACE TRIGGER manager_roll_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_roll_openings
FOR EACH STATEMENT EXECUTE FUNCTION manager_roll_preserve();
CREATE OR REPLACE TRIGGER manager_roll_parameters_immutable BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_roll_parameters
FOR EACH STATEMENT EXECUTE FUNCTION manager_roll_preserve();
