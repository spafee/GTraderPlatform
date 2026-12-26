-- This retention scope is intentionally separate from audit and business
-- history. Missing samples never imply zero pressure or a live gateway.
CREATE TABLE IF NOT EXISTS manager_monitor_samples (
    at timestamptz PRIMARY KEY DEFAULT clock_timestamp(),
    heap_bytes bigint NOT NULL,
    version bigint NOT NULL
);
CREATE TABLE IF NOT EXISTS manager_monitor_alerts (
    id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    code text NOT NULL,
    severity text NOT NULL CHECK(severity IN ('critical','warning')),
    summary text NOT NULL,
    version bigint NOT NULL,
    opened_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    closed_at timestamptz
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_monitor_open ON manager_monitor_alerts(code) WHERE closed_at IS NULL;
CREATE INDEX IF NOT EXISTS manager_monitor_history ON manager_monitor_alerts(closed_at) WHERE closed_at IS NOT NULL;
