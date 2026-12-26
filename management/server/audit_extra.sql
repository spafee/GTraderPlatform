-- Historical rows were inserted only by successful operations. An empty
-- request ID or terminal means those details were never recorded.
ALTER TABLE manager_audit
    ADD COLUMN IF NOT EXISTS request_id text NOT NULL DEFAULT '',
    ADD COLUMN IF NOT EXISTS terminal text NOT NULL DEFAULT '',
    ADD COLUMN IF NOT EXISTS route text NOT NULL DEFAULT '',
    ADD COLUMN IF NOT EXISTS result text NOT NULL DEFAULT 'success'
        CHECK (result IN ('success','rejected','failed'));

CREATE INDEX IF NOT EXISTS manager_audit_request_id ON manager_audit(request_id);
CREATE INDEX IF NOT EXISTS manager_audit_at ON manager_audit(at);
CREATE INDEX IF NOT EXISTS manager_audit_target_id ON manager_audit(target,id DESC);
CREATE INDEX IF NOT EXISTS manager_audit_username_id ON manager_audit(username,id DESC);
