package main

import (
	"context"
	"errors"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// The claim transaction is short. A process lost after claiming cannot
// publish late or silently reissue the export. The next poll expires it.
func claimReport(ctx context.Context, db *pgxpool.Pool) (queuedReport, error) {
	var job queuedReport
	err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(197714,2)"); err != nil {
			return err
		}
		if _, err := tx.Exec(ctx, `WITH lost AS (
       UPDATE manager_report_jobs SET state='failed',query=query-'_desk',error='任务超时，请重新查询',finished_at=clock_timestamp()
       WHERE state='running' AND started_at<now()-interval '2 minutes' RETURNING owner_name,id)
     INSERT INTO manager_audit(username,action,target,reason,result) SELECT owner_name,'报表任务超时',id::text,'超时终止，未重发','failed' FROM lost;
     UPDATE manager_report_jobs SET file=NULL,query=query-'_desk',state='expired',finished_at=coalesce(finished_at,clock_timestamp())
     WHERE expires_at<=now() AND state<>'expired';
     DELETE FROM manager_report_jobs WHERE expires_at<now()-interval '7 days'`); err != nil {
			return err
		}
		err := tx.QueryRow(ctx, `UPDATE manager_report_jobs SET state='running',started_at=clock_timestamp()
    WHERE id=(SELECT id FROM manager_report_jobs WHERE state='queued' AND expires_at>now()
      AND (SELECT count(*) FROM manager_report_jobs WHERE state='running')<2
      ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED)
    RETURNING id::text,owner_name,grants,revision,query-'_desk',query->'_desk'`).Scan(&job.ID, &job.Owner, &job.Grants, &job.Revision, &job.Query, &job.Source)
		if errors.Is(err, pgx.ErrNoRows) {
			return nil
		}
		return err
	})
	return job, err
}

func (job queuedReport) build(ctx context.Context, tx pgx.Tx) ([]byte, int, error) {
	if _, err := tx.Exec(ctx, "SET LOCAL work_mem='16MB'; SET LOCAL statement_timeout='75s'; SET LOCAL max_parallel_workers_per_gather=0"); err != nil {
		return nil, 0, err
	}
	p, grants, err := reportPrincipal(ctx, tx, job.Owner)
	if err != nil {
		return nil, 0, err
	}
	if !p.Can("report.export") || grants != job.Grants {
		return nil, 0, errScope
	}
	k, err := job.Query.exportKind(p)
	if err != nil {
		return nil, 0, err
	}
	if k.Key == performanceKind {
		return job.performanceWorkbook(ctx)
	}
	if k.Key == periodKind {
		return job.periodWorkbook(ctx, tx)
	}
	snap, err := reportSnapshot(ctx, tx, p, k, job.Query)
	if err != nil {
		return nil, 0, err
	}
	if snap.revision != job.Revision {
		return nil, 0, errReportChanged
	}
	st := job.Query.build(k, p, snap.prepared)
	return exportWorkbook(ctx, tx, job, k, st)
}

func runReportJob(ctx context.Context, db *pgxpool.Pool) error {
	job, err := claimReport(ctx, db)
	if err != nil || job.ID == "" {
		return err
	}
	work, cancel := context.WithTimeout(ctx, 90*time.Second)
	defer cancel()
	var file []byte
	var count int
	buildErr := pgx.BeginTxFunc(work, db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var err error
		file, count, err = job.build(work, tx)
		return err
	})
	finish, stop := context.WithTimeout(context.WithoutCancel(ctx), 8*time.Second)
	defer stop()
	return pgx.BeginTxFunc(finish, db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		if buildErr == nil {
			p, grants, err := reportPrincipal(finish, tx, job.Owner)
			if err != nil && !errors.Is(err, errScope) {
				return err
			}
			if err != nil || grants != job.Grants || !p.Can("report.export") {
				buildErr = errScope
			}
		}
		state, message, action := "ready", "", "生成报表"
		if buildErr != nil {
			state, action = "failed", "报表生成失败"
			file = nil
			count = 0
			var bad reportError
			switch {
			case errors.As(buildErr, &bad):
				message = bad.Error()
			case errors.Is(buildErr, errScope), errors.Is(buildErr, errReportChanged):
				message = "数据或授权已变化，请重新查询"
			case work.Err() != nil:
				message = "任务超时或已停止，请缩小范围"
			default:
				message = "报表生成失败，请核对数据或缩小查询范围"
			}
		}
		result, err := tx.Exec(finish, `UPDATE manager_report_jobs SET query=query-'_desk',state=$2,finished_at=clock_timestamp(),row_count=$3,file=$4,error=$5
     WHERE id=$1::text::bigint AND state='running' AND expires_at>clock_timestamp() AND started_at>now()-interval '2 minutes'`,
			job.ID, state, count, file, message)
		if err != nil || result.RowsAffected() == 0 {
			return err
		}
		if state == "failed" {
			_, err := tx.Exec(finish, `INSERT INTO manager_audit(username,action,target,reason,result) VALUES($1,$2,$3,$4,'failed')`, job.Owner, action, job.ID, message)
			return err
		}
		return audit(finish, tx, job.Owner, action, job.ID, "独立报表任务", nil, gin.H{"state": state, "rows": count, "error": message})
	})
}
