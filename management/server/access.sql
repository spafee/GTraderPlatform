-- User groups own data scope. A role only grants actions. There is no
-- many-to-many join that can accidentally pair unrelated scopes and actions.
CREATE TABLE IF NOT EXISTS manager_roles (
    name text PRIMARY KEY CHECK (length(name) BETWEEN 1 AND 40),
    permissions text[] NOT NULL CHECK (cardinality(permissions)>0),
    version bigint NOT NULL DEFAULT 1
);
CREATE TABLE IF NOT EXISTS manager_user_groups (
    name text PRIMARY KEY CHECK (length(name) BETWEEN 1 AND 40),
    role_name text NOT NULL REFERENCES manager_roles(name),
    all_accounts boolean NOT NULL,
    account_groups text[] NOT NULL,
    account_ids text[] NOT NULL,
    version bigint NOT NULL DEFAULT 1,
    CHECK (all_accounts = (cardinality(account_groups) + cardinality(account_ids) = 0))
);
CREATE TABLE IF NOT EXISTS manager_users (
    username text PRIMARY KEY CHECK (username ~ '^[a-z][a-z0-9_]{2,31}$' AND username NOT IN ('admin','viewer','operator')),
    password_hash bytea NOT NULL,
    enabled boolean NOT NULL,
    group_name text NOT NULL REFERENCES manager_user_groups(name),
    version bigint NOT NULL DEFAULT 1
);

-- Upgrade existing operators without changing their password or group.
-- Bootstrap accounts and single-account readers have no editable group.
ALTER TABLE manager_users
    DROP CONSTRAINT IF EXISTS manager_users_username_check,
    ALTER COLUMN group_name DROP NOT NULL,
    ADD COLUMN IF NOT EXISTS department text NOT NULL DEFAULT '' CHECK (length(department)<=40),
    ADD COLUMN IF NOT EXISTS department_version bigint NOT NULL DEFAULT 0 CHECK (department_version>=0),
    ADD COLUMN IF NOT EXISTS account_id text,
    ADD COLUMN IF NOT EXISTS account_run text NOT NULL DEFAULT '',
    ADD COLUMN IF NOT EXISTS must_change boolean NOT NULL DEFAULT false,
    ADD COLUMN IF NOT EXISTS locked boolean NOT NULL DEFAULT false,
    ADD COLUMN IF NOT EXISTS failed_attempts integer NOT NULL DEFAULT 0,
    ADD COLUMN IF NOT EXISTS locked_until timestamptz;
ALTER TABLE manager_users ADD CONSTRAINT manager_users_username_check CHECK (
    username ~ '^[a-z][a-z0-9_]{2,31}$' AND username <> 'operator' AND
    (account_id IS NOT NULL OR account_run='') AND
    CASE WHEN username IN ('admin','viewer') THEN group_name IS NULL AND account_id IS NULL
         ELSE (group_name IS NULL) <> (account_id IS NULL) END
);

CREATE UNIQUE INDEX IF NOT EXISTS manager_users_account ON manager_users(account_run,account_id)
 WHERE account_id IS NOT NULL;

-- Shared across offline API replicas. Never restore these rows from backups.
CREATE TABLE IF NOT EXISTS manager_sessions(
 digest bytea PRIMARY KEY CHECK (octet_length(digest)=32),
 username text NOT NULL,group_name text NOT NULL,role_name text NOT NULL,
 user_version bigint NOT NULL,group_version bigint NOT NULL,role_version bigint NOT NULL,
 started_at timestamptz NOT NULL,expires_at timestamptz NOT NULL CHECK (expires_at>started_at)
);
CREATE INDEX IF NOT EXISTS manager_sessions_expiry ON manager_sessions(expires_at);
CREATE INDEX IF NOT EXISTS manager_sessions_actor ON manager_sessions(username);

-- Authentication material is never part of the business archive.
CREATE TABLE IF NOT EXISTS manager_mfa (
 username text PRIMARY KEY REFERENCES manager_users(username),
 sealed bytea NOT NULL,
 last_step bigint NOT NULL CHECK(last_step>=0)
);
CREATE TABLE IF NOT EXISTS manager_mfa_key (
 singleton boolean PRIMARY KEY DEFAULT true CHECK(singleton),
 fingerprint bytea NOT NULL CHECK(octet_length(fingerprint)=32)
);

-- Empty means all parameter markets, independent of the account scope.
ALTER TABLE manager_user_groups ADD COLUMN IF NOT EXISTS parameter_markets text[] NOT NULL DEFAULT '{}';

-- One personal view per page and data source. Retain the revision on reset
-- so that a stale browser cannot republish the previous filters.
CREATE TABLE IF NOT EXISTS manager_account_views (
 owner_name text NOT NULL REFERENCES manager_users(username),
 page text NOT NULL CHECK (page IN ('accounts','stats','risk')),
 source text NOT NULL CHECK (source IN ('management','run')),
 version bigint NOT NULL CHECK(version>0),
 scope text NOT NULL,
 settings jsonb,
 PRIMARY KEY(owner_name,page,source)
);
