-- Local reporting is isolated from the trading runtime. A revision is bumped
-- once per source statement, not per imported row. Empty bootstrap inserts
-- must not invalidate queued exports on an API or worker restart.
CREATE TABLE IF NOT EXISTS manager_report_sources (
    name text PRIMARY KEY,
    version bigint NOT NULL DEFAULT 1,
    prepared bigint NOT NULL DEFAULT 0
);
INSERT INTO manager_report_sources(name) VALUES ('account'),('book'),('history'),('trade'),('trial'),('risk_cases') ON CONFLICT DO NOTHING;
CREATE OR REPLACE FUNCTION manager_report_dirty() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP<>'TRUNCATE' THEN
        IF NOT EXISTS(SELECT FROM changed) THEN RETURN NULL; END IF;
    END IF;
    UPDATE manager_report_sources SET version=version+1 WHERE name=TG_ARGV[0];
    RETURN NULL;
END $$;
DO $$
DECLARE src record;
BEGIN
    FOR src IN SELECT * FROM (VALUES
        ('manager_accounts','account'), ('manager_account_groups','account'), ('manager_history','history'),
        ('manager_fund_balances','book'), ('manager_ops_fx','book'), ('manager_ops_currency','book'),
        ('manager_trade_cuts','trade'), ('manager_trade_order_facts','trade'),
        ('manager_trade_fill_facts','trade'), ('manager_trade_adjustments','trade'),
        ('manager_trade_counter_facts','trade'), ('manager_ops_exchange','trade'), ('manager_ops_region','trade'),
        ('manager_settlement_trials','trial'), ('manager_settlement_reviews','trial'), ('manager_risk_cases','risk_cases')
    ) AS x(tab,domain) LOOP
        EXECUTE format('CREATE OR REPLACE TRIGGER mgr_report_insert AFTER INSERT ON %I REFERENCING NEW TABLE AS changed FOR EACH STATEMENT EXECUTE FUNCTION manager_report_dirty(%L)',src.tab,src.domain);
        EXECUTE format('CREATE OR REPLACE TRIGGER mgr_report_update AFTER UPDATE ON %I REFERENCING NEW TABLE AS changed FOR EACH STATEMENT EXECUTE FUNCTION manager_report_dirty(%L)',src.tab,src.domain);
        EXECUTE format('CREATE OR REPLACE TRIGGER mgr_report_delete AFTER DELETE ON %I REFERENCING OLD TABLE AS changed FOR EACH STATEMENT EXECUTE FUNCTION manager_report_dirty(%L)',src.tab,src.domain);
        EXECUTE format('CREATE OR REPLACE TRIGGER mgr_report_truncate AFTER TRUNCATE ON %I FOR EACH STATEMENT EXECUTE FUNCTION manager_report_dirty(%L)',src.tab,src.domain);
    END LOOP;
END $$;
CREATE INDEX IF NOT EXISTS manager_report_history_range ON manager_history(trade_day,account_id);
CREATE MATERIALIZED VIEW IF NOT EXISTS manager_report_months AS
SELECT account_id,date_trunc('month',trade_day::timestamp)::date AS month,
       min(trade_day) AS first_day,max(trade_day) AS day,count(*)::bigint AS samples,
       sum(pnl) AS pnl,(array_agg(equity ORDER BY trade_day DESC))[1] AS equity,
       (array_agg(margin ORDER BY trade_day DESC))[1] AS margin
FROM manager_history GROUP BY account_id,date_trunc('month',trade_day::timestamp)::date;
CREATE UNIQUE INDEX IF NOT EXISTS manager_report_month_key ON manager_report_months(month,account_id);
UPDATE manager_report_sources SET prepared=version WHERE name='history' AND prepared=0;

CREATE TABLE IF NOT EXISTS manager_report_plans(
    id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY, owner_name text NOT NULL,
    name text NOT NULL, query jsonb NOT NULL, created_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    UNIQUE(owner_name,name)
);
CREATE TABLE IF NOT EXISTS manager_report_jobs(
    id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY, owner_name text NOT NULL,
    query jsonb NOT NULL, grants text NOT NULL, revision text NOT NULL,
    state text NOT NULL DEFAULT 'queued' CHECK(state IN ('queued','running','ready','failed','expired')),
    created_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    started_at timestamptz, finished_at timestamptz,
    expires_at timestamptz NOT NULL DEFAULT clock_timestamp()+interval '24 hours',
    row_count integer NOT NULL DEFAULT 0, error text NOT NULL DEFAULT '',
    file bytea CHECK(octet_length(file)<=33554432),
    CHECK ((state='ready')=(file IS NOT NULL))
);
CREATE INDEX IF NOT EXISTS manager_report_job_owner ON manager_report_jobs(owner_name,id DESC);
CREATE INDEX IF NOT EXISTS manager_report_pending ON manager_report_jobs(id) WHERE state='queued';
