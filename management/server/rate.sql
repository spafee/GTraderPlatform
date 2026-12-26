-- A rate version is a new proposal, never an edit to an approved snapshot.
-- Batch members are decided together by a different operator.
CREATE TABLE IF NOT EXISTS manager_rate_batches (
    id bigserial PRIMARY KEY,
    proposed_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    proposer text NOT NULL,
    reason text NOT NULL,
    state text NOT NULL DEFAULT 'pending' CHECK (state IN ('pending','approved','rejected')),
    reviewer text NOT NULL DEFAULT '',
    decision_reason text NOT NULL DEFAULT '',
    reviewed_at timestamptz,
    CHECK (reviewer <> proposer),
    CHECK ((state='pending') = (reviewed_at IS NULL))
);
CREATE TABLE IF NOT EXISTS manager_rate_rules (
    batch_id bigint NOT NULL REFERENCES manager_rate_batches(id),
    seq integer NOT NULL,
    kind text NOT NULL CHECK (kind IN ('margin','fee')),
    scope text NOT NULL CHECK (scope IN ('system','exchange','product','contract','group','account')),
    target text NOT NULL,
    currency text NOT NULL REFERENCES manager_ops_currency(code),
    starts date NOT NULL,
    selector jsonb NOT NULL,
    version integer NOT NULL CHECK(version>0),
    rule jsonb NOT NULL,
    PRIMARY KEY(batch_id,seq),
    UNIQUE(batch_id,selector)
);
CREATE INDEX IF NOT EXISTS manager_rate_rules_version ON manager_rate_rules(selector,version DESC);
CREATE INDEX IF NOT EXISTS manager_rate_rules_effective ON manager_rate_rules(currency,scope,target,starts);
