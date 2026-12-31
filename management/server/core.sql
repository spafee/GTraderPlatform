-- This ledger is an offline fixture. Administrative changes never feed an order path.
CREATE TABLE IF NOT EXISTS manager_accounts (
    id text PRIMARY KEY CHECK (id ~ '^[0-9]{6,18}$'),
    name text NOT NULL CHECK (length(name) BETWEEN 1 AND 40),
    group_name text NOT NULL CHECK (group_name IN ('自营交易','量化策略','资产管理','套利对冲')),
    status text NOT NULL CHECK (status IN ('正常','只平仓','已冻结')),
    version bigint NOT NULL DEFAULT 1,
    margin_rate numeric(9,6) NOT NULL DEFAULT 14 CHECK (margin_rate > 0 AND margin_rate <= 100),
    open_rate numeric(9,6) NOT NULL DEFAULT 0.003 CHECK (open_rate BETWEEN 0 AND 100),
    close_rate numeric(9,6) NOT NULL DEFAULT 0.003 CHECK (close_rate BETWEEN 0 AND 100),
    today_rate numeric(9,6) NOT NULL DEFAULT 0.03 CHECK (today_rate BETWEEN 0 AND 100),
    equity numeric(19,2) NOT NULL DEFAULT 0,
    margin numeric(19,2) NOT NULL DEFAULT 0,
    pnl numeric(19,2) NOT NULL DEFAULT 0,
    fee numeric(19,2) NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS manager_audit (
    id bigserial PRIMARY KEY,
    at timestamptz NOT NULL DEFAULT clock_timestamp(),
    username text NOT NULL,
    action text NOT NULL,
    target text NOT NULL,
    reason text NOT NULL,
    before_value jsonb,
    after_value jsonb
);

CREATE TABLE IF NOT EXISTS manager_history (
    account_id text NOT NULL REFERENCES manager_accounts(id),
    trade_day date NOT NULL,
    equity numeric(19,2) NOT NULL,
    margin numeric(19,2) NOT NULL,
    pnl numeric(19,2) NOT NULL,
    PRIMARY KEY(account_id, trade_day)
);


-- Organization is an explicit directory. Parent membership never grants
-- implied access to the children. Names are stable keys for existing grants.
CREATE TABLE IF NOT EXISTS manager_account_groups (
    name text PRIMARY KEY CHECK (length(name) BETWEEN 1 AND 40),
    kind text NOT NULL CHECK (kind IN ('机构','部门','交易团队','自定义')),
    parent text REFERENCES manager_account_groups(name) CHECK (parent<>name),
    version bigint NOT NULL DEFAULT 1
);

-- The four rates are draft settings only. Template changes never update
-- existing accounts or publish executable rates.
CREATE TABLE IF NOT EXISTS manager_account_templates (
    name text PRIMARY KEY CHECK (length(name) BETWEEN 1 AND 40),
    level text NOT NULL CHECK (level IN ('主账户','子账户','交易账户','资金账户')),
    account_type text NOT NULL CHECK (account_type IN ('自营','资管','模拟','测试')),
    status text NOT NULL CHECK (status IN ('正常','只读','只平仓','禁止交易','已冻结')),
    margin_rate numeric(9,6) NOT NULL CHECK (margin_rate>0 AND margin_rate<=100),
    open_rate numeric(9,6) NOT NULL CHECK (open_rate BETWEEN 0 AND 100),
    close_rate numeric(9,6) NOT NULL CHECK (close_rate BETWEEN 0 AND 100),
    today_rate numeric(9,6) NOT NULL CHECK (today_rate BETWEEN 0 AND 100),
    version bigint NOT NULL DEFAULT 1
);
DO $$
BEGIN
    IF NOT EXISTS (SELECT FROM pg_attribute WHERE attrelid='manager_accounts'::regclass AND attname='account_type' AND NOT attisdropped) THEN
        ALTER TABLE manager_accounts
            DROP CONSTRAINT manager_accounts_group_name_check,
            DROP CONSTRAINT manager_accounts_status_check,
            ADD FOREIGN KEY(group_name) REFERENCES manager_account_groups(name),
            ADD CHECK (status IN ('正常','只读','只平仓','禁止交易','已冻结','已停用','已销户')),
            ADD COLUMN level text NOT NULL DEFAULT '交易账户' CHECK (level IN ('主账户','子账户','交易账户','资金账户')),
            ADD COLUMN account_type text NOT NULL DEFAULT '模拟' CHECK (account_type IN ('自营','资管','模拟','测试')),
            ADD COLUMN parent_id text REFERENCES manager_accounts(id) CHECK (id<>parent_id),
            ADD COLUMN template_name text REFERENCES manager_account_templates(name),
            ADD COLUMN template_version bigint,
            ADD CHECK ((level='子账户' AND status<>'已销户')=(parent_id IS NOT NULL)),
            ADD CHECK ((template_name IS NULL)=(template_version IS NULL));
    END IF;
END $$;
-- v7. Preserve the only fact known from each legacy classification.
-- Neither a family link nor a purpose creates a binding or an entitlement.
DO $$
BEGIN
    IF NOT EXISTS (SELECT FROM pg_attribute WHERE attrelid='manager_accounts'::regclass AND attname='purpose' AND NOT attisdropped) THEN
        ALTER TABLE manager_accounts
            DROP CONSTRAINT manager_accounts_level_check,
            ALTER COLUMN level SET DEFAULT '独立账户',
            ADD COLUMN purpose text NOT NULL DEFAULT '交易账户' CHECK (purpose IN ('交易账户','资金账户','未设置'));
        UPDATE manager_accounts SET
            purpose=CASE WHEN level IN ('资金账户','交易账户') THEN level ELSE '未设置' END,
            level=CASE WHEN level IN ('资金账户','交易账户') THEN '独立账户' ELSE level END;
        ALTER TABLE manager_accounts ADD CHECK (level IN ('独立账户','主账户','子账户'));

        ALTER TABLE manager_account_templates
            DROP CONSTRAINT manager_account_templates_level_check,
            ADD COLUMN purpose text NOT NULL DEFAULT '未设置' CHECK (purpose IN ('交易账户','资金账户','未设置'));
        UPDATE manager_account_templates SET
            purpose=CASE WHEN level IN ('资金账户','交易账户') THEN level ELSE '未设置' END,
            level=CASE WHEN level IN ('资金账户','交易账户') THEN '独立账户' ELSE level END;
        ALTER TABLE manager_account_templates ADD CHECK (level IN ('独立账户','主账户','子账户'));
    END IF;
END $$;
CREATE INDEX IF NOT EXISTS manager_accounts_parent ON manager_accounts(parent_id) WHERE parent_id IS NOT NULL;

CREATE TABLE IF NOT EXISTS manager_account_funds (
    account_id text NOT NULL REFERENCES manager_accounts(id),
    fund_id text NOT NULL REFERENCES manager_accounts(id) CHECK (fund_id<>account_id),
    PRIMARY KEY(account_id,fund_id)
);
CREATE INDEX IF NOT EXISTS manager_account_fund_links ON manager_account_funds(fund_id);
CREATE TABLE IF NOT EXISTS manager_account_traders (
    account_id text NOT NULL REFERENCES manager_accounts(id),
    trader text NOT NULL,
    PRIMARY KEY(account_id,trader)
);
CREATE TABLE IF NOT EXISTS manager_account_counters (
    account_id text NOT NULL REFERENCES manager_accounts(id),
    counter text NOT NULL,
    external text NOT NULL,
    PRIMARY KEY(account_id,counter,external)
);

-- Terminal events are synthetic, unrelated to the manager's real web sessions.
CREATE TABLE IF NOT EXISTS manager_account_terminals (
    account_id text NOT NULL REFERENCES manager_accounts(id),
    id text NOT NULL,
    name text NOT NULL,
    enabled boolean NOT NULL,
    online boolean NOT NULL CHECK (NOT online OR enabled),
    last_login timestamptz NOT NULL,
    PRIMARY KEY(account_id,id)
);
CREATE TABLE IF NOT EXISTS manager_account_events (
    id bigserial PRIMARY KEY,
    account_id text NOT NULL,
    terminal text NOT NULL,
    at timestamptz NOT NULL DEFAULT clock_timestamp(),
    action text NOT NULL,
    FOREIGN KEY(account_id,terminal) REFERENCES manager_account_terminals(account_id,id)
);
CREATE INDEX IF NOT EXISTS manager_account_events_recent ON manager_account_events(account_id,at DESC,id DESC);

-- The original CNY portfolio mirrors the fund book's distinct hold buckets.
ALTER TABLE manager_accounts
    ADD COLUMN IF NOT EXISTS held numeric(19,2) NOT NULL DEFAULT 0 CHECK(held>=0),
    ADD COLUMN IF NOT EXISTS frozen_margin numeric(19,2) NOT NULL DEFAULT 0 CHECK(frozen_margin>=0),
    ADD COLUMN IF NOT EXISTS frozen_fee numeric(19,2) NOT NULL DEFAULT 0 CHECK(frozen_fee>=0);
