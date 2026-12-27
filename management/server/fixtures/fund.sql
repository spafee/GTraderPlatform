-- Explicit synthetic CNY breakdowns for the original twelve fixtures. Other
-- migrated accounts have no invented P&L split or previous-day equity.
WITH example(account_id,realized,unrealized) AS (VALUES
   ('8001001',30000.00,8560.23),('8001002',20000.00,6780.80),('8001003',-6000.00,-2540.00),
   ('8001004',22000.00,-796.50),('8001005',10000.00,8260.00),('8001006',5500.00,1930.28),
   ('8001007',7500.00,2303.87),('8001008',-2500.00,-717.50),('8001009',3000.00,1275.42),
   ('8001010',1000.00,328.70),('8001011',500.00,170.20),('8001012',0.00,0.00)
)
INSERT INTO manager_fund_balances(account_id,currency,day,opening_balance,prev_equity,balance,equity,margin,
    frozen_margin,frozen_fee,held,fee,realized,unrealized,pnl,updated_at)
SELECT a.id,'CNY',DATE '2026-12-25',h.equity,h.equity,a.equity-coalesce(e.unrealized,0),a.equity,a.margin,
       a.frozen_margin,a.frozen_fee,a.held,a.fee,e.realized,e.unrealized,a.pnl,TIMESTAMPTZ '2026-12-25 15:00:00+08'
FROM manager_accounts a LEFT JOIN example e ON e.account_id=a.id
LEFT JOIN manager_history h ON h.account_id=a.id AND h.trade_day=DATE '2026-12-24'
WHERE NOT EXISTS (SELECT FROM manager_fund_balances b WHERE b.account_id=a.id AND b.currency='CNY')
ON CONFLICT DO NOTHING;
INSERT INTO manager_fund_balances(account_id,currency,day,opening_balance,prev_equity,balance,equity,
    realized,unrealized,updated_at)
VALUES ('8001001','USD','2026-12-25',1000.00,1000.00,1000.00,1000.00,0.00,0.00,TIMESTAMPTZ '2026-12-25 15:00:00+08')
ON CONFLICT DO NOTHING;

-- New accounts begin with a CNY ledger only. A single statement also handles
-- bulk account creation. Never reinitialize an existing account on restart.
CREATE OR REPLACE FUNCTION manager_open_cny_book() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    INSERT INTO manager_fund_balances(account_id,currency,day,opening_balance,balance,equity,margin,
        frozen_margin,frozen_fee,held,fee,pnl)
    SELECT id,'CNY',DATE '2026-12-25',0.00,equity,equity,margin,frozen_margin,frozen_fee,held,fee,pnl
    FROM new_accounts;
    RETURN NULL;
END $$;
CREATE OR REPLACE TRIGGER manager_fund_open AFTER INSERT ON manager_accounts
REFERENCING NEW TABLE AS new_accounts FOR EACH STATEMENT EXECUTE FUNCTION manager_open_cny_book();
