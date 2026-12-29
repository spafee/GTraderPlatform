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

-- One connected group of [first free rank, end rank, demand] triples,
-- ordered by end rank. Take the earliest available ranks for each deadline:
-- any later claim can exchange an earlier rank for a later one. Work on
-- whole spans, including when the omitted sequence numbers exceed bigint.
CREATE OR REPLACE FUNCTION manager_revision_slots_fit(claims numeric[][])
RETURNS boolean LANGUAGE plpgsql IMMUTABLE STRICT AS $$
DECLARE
 claim numeric[];
 occupied nummultirange := '{}';
 span numrange;
 remaining numeric;
 taken numeric;
BEGIN
 FOREACH claim SLICE 1 IN ARRAY claims LOOP
   remaining := claim[3];
   FOR span IN SELECT unnest(nummultirange(numrange(claim[1],claim[2])) - occupied) LOOP
     taken := least(remaining,upper(span)-lower(span));
     occupied := occupied + nummultirange(numrange(lower(span),lower(span)+taken));
     remaining := remaining-taken;
     EXIT WHEN remaining=0;
   END LOOP;
   IF remaining>0 THEN RETURN false; END IF;
 END LOOP;
 RETURN true;
END $$;
