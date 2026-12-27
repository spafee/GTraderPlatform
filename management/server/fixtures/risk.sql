INSERT INTO manager_risk_marks(source,day,account_id,currency,cutoff,observed_at,pnl)
SELECT c.source,c.day,c.account_id,'CNY',c.cutoff,(c.day+m.t) AT TIME ZONE 'Asia/Shanghai',m.pnl
FROM manager_trade_cuts c CROSS JOIN (VALUES
    (TIME '09:00',0.00),(TIME '10:00',12000.00),(TIME '11:00',-8000.00),
    (TIME '13:00',18000.00),(TIME '14:00',9500.00),(TIME '15:00',38560.23)
) m(t,pnl)
WHERE c.source='simulation' AND c.day=DATE '2026-12-25' AND c.account_id='8001001'
  AND c.cutoff=1000 AND c.as_of=TIMESTAMPTZ '2026-12-25 15:00:00+08'
ON CONFLICT DO NOTHING;
