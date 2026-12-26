-- name: RecordRuntime :execrows
INSERT INTO manager_runtime_samples(run_id,sequence_no,generation_id,business_day,source_at,snapshot)
VALUES (sqlc.arg(run_id),sqlc.arg(sequence_no)::text::numeric,sqlc.arg(generation_id),sqlc.arg(day_key)::text::date,
 sqlc.arg(source_time)::text::timestamptz,sqlc.arg(snapshot))
ON CONFLICT DO NOTHING;

-- name: ReadRuntime :one
SELECT sequence_no::text AS seq,snapshot,captured_at,source_at
FROM manager_runtime_samples WHERE run_id=$1 ORDER BY sequence_no DESC LIMIT 1;

-- name: PruneRuntime :exec
DELETE FROM manager_runtime_samples AS old where old.run_id=$1 AND old.sequence_no < (
 SELECT x.sequence_no FROM manager_runtime_samples x WHERE x.run_id=$1 ORDER BY sequence_no DESC OFFSET 119 LIMIT 1
);
