-- Separate management state for independent, isolated offline segments.
-- Persist intent before leaving PostgreSQL. Missing results are unresolved.
CREATE TABLE IF NOT EXISTS manager_platform (
 day date PRIMARY KEY,
 requested_by text NOT NULL,
 reason text NOT NULL,
 requested_at timestamptz NOT NULL DEFAULT now(),
 observed_at timestamptz,
 evidence jsonb,
 state text NOT NULL DEFAULT 'unknown'
  CHECK (state IN ('unknown','prepared','confirmed','conflict','rejected')),
 CHECK (evidence IS NOT NULL OR state='unknown')
);
