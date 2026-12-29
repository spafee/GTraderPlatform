-- Monitoring only. The local sequence spans events, bindings and replaceable status.
CREATE TABLE IF NOT EXISTS manager_v2_windows(
 run text PRIMARY KEY, part text NOT NULL, seq numeric(20) NOT NULL,
 seen_at timestamptz NOT NULL, diagnostics jsonb NOT NULL, state text NOT NULL
);
CREATE TABLE IF NOT EXISTS manager_v2_events(
 run text NOT NULL, seq numeric(20) NOT NULL, day date NOT NULL,
 account text NOT NULL, kind text NOT NULL, body jsonb NOT NULL,
 PRIMARY KEY(run,seq)
);
CREATE INDEX IF NOT EXISTS manager_v2_lookup ON manager_v2_events(run,day,account,seq DESC);
CREATE INDEX IF NOT EXISTS manager_v2_fill_target ON manager_v2_events
  (run,(body->>'venue'),(body->>'venue_session'),(body->>'execution')) WHERE kind='fill';

-- Sealed controller evidence is never sourced from the rolling monitor pages.
CREATE TABLE IF NOT EXISTS manager_v2_proofs(
 run text NOT NULL, line bigint NOT NULL, day date NOT NULL, account text NOT NULL,
 kind text NOT NULL, body jsonb NOT NULL, comparison text NOT NULL,
 PRIMARY KEY(run,line)
);
CREATE INDEX IF NOT EXISTS manager_v2_proof_lookup ON manager_v2_proofs(run,day,account,line DESC);
CREATE TABLE IF NOT EXISTS manager_v2_checks(
 run text PRIMARY KEY, observed numeric(20) NOT NULL, segments bigint NOT NULL,
 confirmed bigint NOT NULL, frozen boolean NOT NULL, captured_at timestamptz NOT NULL DEFAULT clock_timestamp()
);
-- Existing checks retain their original cut. Null means no verified summary.
ALTER TABLE manager_v2_checks ADD COLUMN IF NOT EXISTS summary jsonb;
