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
