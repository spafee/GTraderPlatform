-- Amounts committed to continuous books may never fund a second debit.
-- The admin ledger still shows gross trading availability separately.
ALTER TABLE manager_fund_balances ADD COLUMN IF NOT EXISTS allocated numeric NOT NULL DEFAULT 0 CHECK(allocated>=0);
DO $$
BEGIN
 IF EXISTS(SELECT FROM manager_installation WHERE version<3) THEN
   UPDATE manager_fund_balances b SET allocated=f.reserved,version=b.version+1,updated_at=clock_timestamp()
    FROM manager_portfolio_funds f WHERE b.account_id=f.account_id AND b.currency=f.currency;
   -- Recover whole-book budgets only from the first pinned owner snapshot.
   WITH originals AS (
    SELECT DISTINCT ON (o.account_id) o.account_id,
      t.basis#>>'{Current,Terms,Currency}' AS currency,
      (t.basis#>>'{Current,View,opening}')::numeric AS amount
    FROM manager_daily_owners o LEFT JOIN manager_daily_terms t USING(market)
    WHERE o.stream IS NULL ORDER BY o.account_id,t.day,t.run)
   UPDATE manager_fund_balances b SET allocated=o.amount,version=b.version+1,updated_at=clock_timestamp()
    FROM originals o WHERE o.account_id=b.account_id AND o.currency=b.currency;
   IF EXISTS(SELECT FROM manager_daily_owners o WHERE o.stream IS NULL AND NOT EXISTS(
      SELECT FROM manager_fund_balances b WHERE b.account_id=o.account_id AND b.allocated>0))
    OR EXISTS(SELECT FROM manager_fund_balances WHERE allocated>0 AND allocated>available)
    THEN RAISE EXCEPTION 'reconcile existing continuous allocations before migration'; END IF;
 END IF;
END $$;
CREATE OR REPLACE FUNCTION manager_allocation_guard() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
 IF NEW.allocated < OLD.allocated OR (NEW.allocated>0 AND
    NEW.equity-NEW.margin-NEW.frozen_margin-NEW.frozen_fee-NEW.held < NEW.allocated)
 THEN RAISE EXCEPTION 'continuous book budget is reserved' USING ERRCODE='23514'; END IF;
 RETURN NEW;
END $$;
CREATE OR REPLACE TRIGGER manager_guard_allocation BEFORE UPDATE ON manager_fund_balances
FOR EACH ROW EXECUTE FUNCTION manager_allocation_guard();

-- Only the allocation posting transaction may extend this interval. Old
-- versions have no evidence, so migrations grant no retrospective continuity.
ALTER TABLE manager_accounts ADD COLUMN IF NOT EXISTS allocation_versions int8range NOT NULL DEFAULT 'empty';
