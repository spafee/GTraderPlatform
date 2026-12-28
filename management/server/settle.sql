-- A trial and its review are independent append-only records. Neither record
-- is a platform settlement or an instruction to post or to change the day.
CREATE TABLE IF NOT EXISTS manager_settlement_trials(
    id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    day date NOT NULL,
    scope text NOT NULL CHECK(scope IN ('system','market','exchange','group','account')),
    target text NOT NULL,
    kind text NOT NULL CHECK(kind IN ('trial','correction','recalc')),
    base_id bigint REFERENCES manager_settlement_trials(id),
    contract text NOT NULL,
    price text NOT NULL,
    members text[] NOT NULL CHECK(cardinality(members)>0),
    digest text NOT NULL,
    statement jsonb NOT NULL CHECK(statement->>'source'='simulation' AND statement->>'frozen'='true'),
    applicant text NOT NULL,
    reason text NOT NULL,
    submitted_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    CHECK ((kind='trial')=(base_id IS NULL)),
    CHECK ((kind='correction')=(contract<>'' AND price<>'')),
    UNIQUE(id,applicant)
);
CREATE INDEX IF NOT EXISTS manager_settlement_trials_scope ON manager_settlement_trials(day,scope,target,id DESC);
CREATE TABLE IF NOT EXISTS manager_settlement_reviews(
    trial_id bigint PRIMARY KEY,
    applicant text NOT NULL,
    state text NOT NULL CHECK(state IN ('approved','rejected')),
    reviewer text NOT NULL CHECK(reviewer<>applicant),
    review_note text NOT NULL,
    reviewed_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    FOREIGN KEY(trial_id,applicant) REFERENCES manager_settlement_trials(id,applicant)
);
-- Only this pointer moves. A stale proposal may not replace another operator's
-- pending application, nor may it branch off an obsolete approved snapshot.
CREATE TABLE IF NOT EXISTS manager_settlement_heads(
    day date NOT NULL,
    scope text NOT NULL,
    target text NOT NULL,
    approved_id bigint REFERENCES manager_settlement_trials(id),
    pending_id bigint REFERENCES manager_settlement_trials(id),
    PRIMARY KEY(day,scope,target)
);
CREATE OR REPLACE FUNCTION manager_keep_trial() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'immutable trial or review';
END $$;
CREATE OR REPLACE TRIGGER manager_keep_trial BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_settlement_trials
    FOR EACH STATEMENT EXECUTE FUNCTION manager_keep_trial();
CREATE OR REPLACE TRIGGER manager_keep_review BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_settlement_reviews
    FOR EACH STATEMENT EXECUTE FUNCTION manager_keep_trial();
