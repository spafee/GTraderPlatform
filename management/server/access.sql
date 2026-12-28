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

-- Shared across offline API replicas. Never restore these rows from backups.
CREATE TABLE IF NOT EXISTS manager_sessions(
 digest bytea PRIMARY KEY CHECK (octet_length(digest)=32),
 username text NOT NULL,group_name text NOT NULL,role_name text NOT NULL,
 user_version bigint NOT NULL,group_version bigint NOT NULL,role_version bigint NOT NULL,
 started_at timestamptz NOT NULL,expires_at timestamptz NOT NULL CHECK (expires_at>started_at)
);
CREATE INDEX IF NOT EXISTS manager_sessions_expiry ON manager_sessions(expires_at);
CREATE INDEX IF NOT EXISTS manager_sessions_actor ON manager_sessions(username);
