-- The signed-off observation remains an immutable snapshot. Workflow actions
-- append annotations without posting or changing any money.
CREATE TABLE IF NOT EXISTS manager_reconcile (
    id bigserial PRIMARY KEY,
    account_id text NOT NULL REFERENCES manager_accounts(id),
    day date NOT NULL,
    cutoff timestamptz NOT NULL,
    counter text NOT NULL,
    external text NOT NULL,
    digest text NOT NULL,
    snapshot jsonb NOT NULL,
    issues integer NOT NULL CHECK (issues>=0),
    creator text NOT NULL,
    reason text NOT NULL,
    created_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    UNIQUE(account_id,digest)
);
CREATE INDEX IF NOT EXISTS manager_reconcile_history ON manager_reconcile(account_id,id DESC);
CREATE TABLE IF NOT EXISTS manager_reconcile_events (
    reconcile_id bigint NOT NULL REFERENCES manager_reconcile(id),
    version integer NOT NULL,
    state text NOT NULL CHECK(state IN ('open','pending','tracked','verified')),
    actor text NOT NULL,
    reason text NOT NULL,
    at timestamptz NOT NULL DEFAULT clock_timestamp(),
    PRIMARY KEY(reconcile_id,version)
);
