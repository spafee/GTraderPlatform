-- Isolated counters for one explicitly named offline run. The monotonic
-- sample sequence is not a business cut or an external acknowledgment.
CREATE TABLE IF NOT EXISTS manager_runtime_samples (
 run_id text NOT NULL, sequence_no numeric(20,0) NOT NULL,
 generation_id text NOT NULL, business_day date NOT NULL,
 captured_at timestamptz NOT NULL DEFAULT clock_timestamp(),
 source_at timestamptz NOT NULL, snapshot jsonb NOT NULL,
 PRIMARY KEY (run_id,sequence_no)
);
