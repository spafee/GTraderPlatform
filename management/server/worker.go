package main

import (
	"context"
	"log"
	"sync"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

type scheduledJob struct {
	name               string
	interval, deadline time.Duration
	run                func(context.Context, *pgxpool.Pool) error
}

// Dedicated loops avoid delaying a day check or heartbeat behind a workbook.
// Only DB-claimed work is eligible. Never poll a settlement delivery for retry.
func workers(parent context.Context, db *pgxpool.Pool, jobs ...scheduledJob) func() {
	ctx, stop := context.WithCancel(parent)
	var wg sync.WaitGroup
	for _, job := range jobs {
		wg.Add(1)
		go func() {
			defer wg.Done()
			ticker := time.NewTicker(job.interval)
			defer ticker.Stop()
			for ctx.Err() == nil {
				// Market schedules bound selection and each admitted owner
				// separately so a slow first wave cannot starve later streams.
				single := ctx
				cancel := context.CancelFunc(func() {})
				if job.deadline > 0 {
					single, cancel = context.WithTimeout(ctx, job.deadline)
				}
				err := job.execute(single, db)
				cancel()
				if err != nil && ctx.Err() == nil {
					log.Printf("offline %s: %T", job.name, err)
				}
				select {
				case <-ctx.Done():
					return
				case <-ticker.C:
				}
			}
		}()
	}
	return func() { stop(); wg.Wait() }
}
func refreshPendingHistory(ctx context.Context, db *pgxpool.Pool) error {
	var stale bool
	if err := db.QueryRow(ctx, "SELECT prepared IS DISTINCT FROM version FROM manager_report_sources WHERE name='history'").Scan(&stale); err != nil || !stale {
		return err
	}
	return refreshReportHistory(ctx, db)
}

// Separate pool ownership also in standalone mode. The clock cannot
// queue behind workbook scans, historical projections or calculations.
func jobPool(ctx context.Context, db *pgxpool.Pool, limit int32) (*pgxpool.Pool, error) {
	cfg := db.Config()
	cfg.MaxConns = limit
	cfg.MinConns = 0
	cfg.MinIdleConns = 0
	return pgxpool.NewWithConfig(ctx, cfg)
}

func operatorJobs() []scheduledJob {
	return []scheduledJob{
		{"market schedule", time.Second, 0, runMarketSchedules},
		{"revision publication", time.Second, 12 * time.Second, publishRevisions},
		{"market calendar", 15 * time.Second, 10 * time.Second, runRollovers},
		{"offline permissions", time.Second, 3 * time.Second, receivePermissions},
	}
}
func analyticsJobs() []scheduledJob {
	return []scheduledJob{
		{"event projection", 10 * time.Second, 8 * time.Second, projectEvents},
		{"runtime projection", 5 * time.Second, 4 * time.Second, sampleRuntime},
		{"monthly history", 5 * time.Minute, 90 * time.Second, refreshPendingHistory},
		{"spreadsheet", time.Second, 120 * time.Second, runReportJob},
	}
}

// Separate loop and connection budget. Neither task can trigger publication.
func calculationJobs() []scheduledJob {
	return []scheduledJob{
		{"market settlement", time.Second, 0, runSettlements},
		{"revision calculation", 500 * time.Millisecond, 90 * time.Second, calculatePending},
	}
}

func (job scheduledJob) execute(ctx context.Context, db *pgxpool.Pool) error {
	if runtimeDay != "" {
		switch job.name {
		case "runtime projection", "event projection", "monitor":
		default:
			release, err := guardCut(ctx)
			if err != nil {
				return err
			}
			defer release()
		}
	}
	return job.run(ctx, db)
}
