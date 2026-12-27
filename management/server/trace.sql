-- Link the proposing HTTP request to durable jobs, even across process restarts.
-- Leave provenance unknown for older jobs.
ALTER TABLE manager_market_versions ADD COLUMN IF NOT EXISTS request_id text;
ALTER TABLE manager_revision_jobs ADD COLUMN IF NOT EXISTS request_id text;
CREATE INDEX IF NOT EXISTS manager_market_request ON manager_market_versions(request_id);
CREATE INDEX IF NOT EXISTS manager_revision_request ON manager_revision_jobs(request_id);
CREATE INDEX IF NOT EXISTS manager_market_run_version ON manager_market_runs(version,id DESC);
