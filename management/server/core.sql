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

-- Only new fixture rows receive simulated weekday history. A restart must never
-- overwrite an operator's version or manufacture history for newly opened accounts.
WITH seeded AS (
    INSERT INTO manager_accounts(id, name, group_name, status, equity, margin, pnl, fee)
    VALUES
        ('8001001','自营一号','自营交易','正常',2863950.24,937820,38560.23,1472.60),
        ('8001002','量化趋势 A','量化策略','正常',1982600.00,811300,26780.80,1356.30),
        ('8001003','稳健增长一号','资产管理','正常',1658820.50,464500,-8540.00,1240.00),
        ('8001004','跨期套利','套利对冲','正常',1435600.00,983240,21203.50,1123.70),
        ('8001005','自营二号','自营交易','正常',1285600.65,562000,18260.00,1007.40),
        ('8001006','多因子精选','量化策略','正常',920430.80,316820,7430.28,891.10),
        ('8001007','全球配置','资产管理','正常',710080.00,158302,9803.87,774.80),
        ('8001008','指数增强','量化策略','正常',680300.50,203510,-3217.50,658.50),
        ('8001009','跨品种对冲','套利对冲','只平仓',510060.00,382545,4575.42,542.20),
        ('8001010','自营三号','自营交易','正常',420030.00,130000,1328.70,425.90),
        ('8001011','稳健增长二号','资产管理','正常',328600.00,83200,-670.20,309.60),
        ('8001012','中性策略 B','量化策略','已冻结',182500.00,0,0,0)
    ON CONFLICT (id) DO NOTHING
    RETURNING id, equity, margin, pnl
), calendar AS (
    SELECT DATE '2026-12-25' - d AS day, row_number() OVER (ORDER BY d)::integer - 1 AS n
    FROM generate_series(1,140) AS days(d)
    WHERE extract(isodow FROM DATE '2026-12-25' - d) <= 5
), snapshots AS (
    SELECT id, day, n,
           round((equity-pnl) * (1 - n * 0.0025 +
               (mod(n*37, 23) - mod(n*15, 13))*0.0015 +
               (mod(n*7, 41) - mod(n*11, 29))*0.001), 2) AS balance,
           round(margin * (1 - n*0.0015 + mod(n*7,11)*0.003), 2) AS held
    FROM seeded CROSS JOIN calendar WHERE n < 90
), deltas AS (
    SELECT *, balance - lag(balance) OVER (PARTITION BY id ORDER BY day) AS daily
    FROM snapshots
)
INSERT INTO manager_history(account_id, trade_day, equity, margin, pnl)
SELECT id, day, balance, held, daily FROM deltas WHERE n < 89;
