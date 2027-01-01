-- Each approved grant is a dated snapshot. Editing a template is never
-- authorization to change existing account permissions.
CREATE TABLE IF NOT EXISTS manager_mandate_templates (
 name text PRIMARY KEY,
 version bigint NOT NULL DEFAULT 1 CHECK(version>0),
 policy jsonb NOT NULL
);
CREATE TABLE IF NOT EXISTS manager_mandates (
 id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
 account text NOT NULL REFERENCES manager_accounts(id),
 account_version bigint NOT NULL,
 starts date NOT NULL,
 ends date CHECK(ends>=starts),
 template text NOT NULL,
 template_version bigint NOT NULL,
 policy jsonb NOT NULL,
 applicant text NOT NULL,
 reason text NOT NULL,
 submitted_at timestamptz NOT NULL DEFAULT now(),
 state text NOT NULL DEFAULT 'pending' CHECK(state IN ('pending','approved','rejected')),
 reviewer text NOT NULL DEFAULT '',
 review_note text NOT NULL DEFAULT '',
 reviewed_at timestamptz,
 CHECK((state='pending' AND reviewer='' AND reviewed_at IS NULL)
       OR (state<>'pending' AND reviewer<>'' AND reviewer<>applicant AND reviewed_at IS NOT NULL))
);
CREATE UNIQUE INDEX IF NOT EXISTS manager_mandate_one_pending ON manager_mandates(account) WHERE state='pending';
CREATE INDEX IF NOT EXISTS manager_mandate_effective ON manager_mandates(account,starts DESC,id DESC) WHERE state='approved';

-- Approved revocations supersede even older future-dated grants. They
-- remain in history and cannot be expired to resurrect prior permissions.
ALTER TABLE manager_mandates ADD COLUMN IF NOT EXISTS revokes bigint REFERENCES manager_mandates(id);
ALTER TABLE manager_mandates ADD COLUMN IF NOT EXISTS command uuid;
CREATE UNIQUE INDEX IF NOT EXISTS manager_mandate_command ON manager_mandates(command);
CREATE TABLE IF NOT EXISTS manager_offline_permissions(
 command uuid PRIMARY KEY REFERENCES manager_mandates(command), mandate bigint NOT NULL UNIQUE REFERENCES manager_mandates(id),
 account text NOT NULL REFERENCES manager_accounts(id), payload jsonb NOT NULL,
 receipt uuid NOT NULL DEFAULT gen_random_uuid() UNIQUE, received timestamptz NOT NULL DEFAULT clock_timestamp()
);
CREATE OR REPLACE FUNCTION manager_preserve_grant() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
 RAISE EXCEPTION 'offline permission receipts are immutable';
END $$;
CREATE OR REPLACE TRIGGER manager_offline_permission_history BEFORE UPDATE OR DELETE OR TRUNCATE ON manager_offline_permissions
FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_grant();
CREATE INDEX IF NOT EXISTS manager_mandate_dispatch ON manager_mandates(id) WHERE command IS NOT NULL;

-- Trading identities never inherit management sessions. A missing policy
-- grants no login. The newest approved row replaces every earlier version.
CREATE TABLE IF NOT EXISTS manager_trader_login_policy (
 id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
 trader text NOT NULL,
 restrict_mac boolean NOT NULL DEFAULT true,
 addresses text[] NOT NULL DEFAULT '{}',
 public_keys text[] NOT NULL DEFAULT '{}',
 applicant text NOT NULL,
 reason text NOT NULL,
 submitted_at timestamptz NOT NULL DEFAULT now(),
 state text NOT NULL DEFAULT 'pending' CHECK(state IN ('pending','approved','rejected')),
 reviewer text,
 note text,
 reviewed_at timestamptz,
 CHECK(reviewer IS NULL OR reviewer<>applicant)
);
CREATE UNIQUE INDEX IF NOT EXISTS trader_one_pending ON manager_trader_login_policy(trader) WHERE state='pending';
CREATE INDEX IF NOT EXISTS trader_effective ON manager_trader_login_policy(trader,id DESC) WHERE state='approved';
CREATE TABLE IF NOT EXISTS manager_trader_sessions (
 digest bytea PRIMARY KEY,
 policy bigint NOT NULL REFERENCES manager_trader_login_policy(id),
 nonce text UNIQUE NOT NULL,
 accounts jsonb NOT NULL,
 expires_at timestamptz NOT NULL
);
CREATE INDEX IF NOT EXISTS trader_session_expiry ON manager_trader_sessions(expires_at);

-- Explicit wall-clock bounds on trader credentials, independent of the
-- trading-day windows on each underlying account mandate.
ALTER TABLE manager_trader_login_policy
 ADD COLUMN IF NOT EXISTS preferred_account text NOT NULL DEFAULT '',
 ADD COLUMN IF NOT EXISTS valid_from timestamptz,
 ADD COLUMN IF NOT EXISTS valid_until timestamptz;

-- Pin a private, in-memory simulation to the first validated login of
-- the business day. Loss of that process must not re-grant opening cash.
CREATE TABLE IF NOT EXISTS manager_trader_desks (
 day date PRIMARY KEY,
 epoch text UNIQUE NOT NULL CHECK(length(epoch)>0),
 started_at timestamptz NOT NULL DEFAULT clock_timestamp()
);
-- Old sessions have no book identity. Preserve their nonce tombstones.
ALTER TABLE manager_trader_sessions ADD COLUMN IF NOT EXISTS epoch text REFERENCES manager_trader_desks(epoch);

-- Created only after the dedicated HTTP server drains cleanly. Recovery
-- consumes the complete image in the same transaction as session expiry.
CREATE TABLE IF NOT EXISTS manager_trader_handoff (
 epoch text PRIMARY KEY REFERENCES manager_trader_desks(epoch),
 payload bytea NOT NULL CHECK(octet_length(payload) BETWEEN 1 AND 67108864),
 digest bytea NOT NULL CHECK(octet_length(digest)=32),
 event_count integer NOT NULL CHECK(event_count BETWEEN 0 AND 12288),
 row_count integer NOT NULL CHECK(row_count BETWEEN 0 AND 4096),
 order_count integer NOT NULL CHECK(order_count BETWEEN 0 AND row_count),
 sealed_at timestamptz NOT NULL DEFAULT clock_timestamp()
);
