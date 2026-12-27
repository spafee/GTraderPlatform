package main

import (
	"context"
	"github.com/jackc/pgx/v5/pgxpool"
)

// Independent offline projection, never a live account authorization. The
// local consumer appends the grant and receipt in a single transaction.
// A restart reads committed keys and cannot create a second effect.
func receivePermissions(ctx context.Context, db *pgxpool.Pool) error {
	_, err := db.Exec(ctx, `WITH incoming AS (
 SELECT m.* FROM manager_mandates m WHERE m.command IS NOT NULL AND m.state='approved'
 AND NOT EXISTS(SELECT FROM manager_offline_permissions e WHERE e.command=m.command)
 ORDER BY m.id LIMIT 100 FOR UPDATE OF m SKIP LOCKED)
 INSERT INTO manager_offline_permissions(command,mandate,account,payload)
 SELECT command,id,account,to_jsonb(incoming) FROM incoming ON CONFLICT(command) DO NOTHING`)
	return err
}
