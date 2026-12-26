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
