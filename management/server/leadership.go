package main

import (
	"context"
	"log"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// Only coordinates management pollers sharing one PostgreSQL primary.
// It never grants execution ownership. Transactional claims and unique
// nonces remain mandatory on every task after an interrupted heartbeat.
func electWorkers(parent context.Context, db *pgxpool.Pool, lane string, start func(context.Context) func()) func() {
	ctx, cancel := context.WithCancel(parent)
	done := make(chan struct{})
	go func() {
		defer close(done)
		for ctx.Err() == nil {
			if err := serveLeader(ctx, db, lane, start); err != nil && ctx.Err() == nil {
				log.Printf("management lane %s inactive: %T", lane, err)
			}
			select {
			case <-ctx.Done():
				return
			case <-time.After(time.Second):
			}
		}
	}()
	return func() { cancel(); <-done }
}

func serveLeader(ctx context.Context, db *pgxpool.Pool, lane string, start func(context.Context) func()) error {
	// A private connection is never returned to a pool with a session lock.
	attempt, end := context.WithTimeout(ctx, 4*time.Second)
	defer end()
	conn, err := pgx.ConnectConfig(attempt, db.Config().ConnConfig.Copy())
	if err != nil {
		return err
	}
	defer func() {
		closeCtx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		_ = conn.Close(closeCtx)
	}()
	var leader bool
	if err = conn.QueryRow(attempt, `SELECT pg_try_advisory_lock(197716,hashtext(current_schema()||'/'||$1::text))`, lane).Scan(&leader); err != nil || !leader {
		return err
	}
	end()
	active, stop := context.WithCancel(ctx)
	drain := start(active)
	defer drain()
	defer stop()
	log.Printf("management lane %s active", lane)
	tick := time.NewTicker(time.Second)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil
		case <-tick.C:
			probe, cancel := context.WithTimeout(ctx, 2*time.Second)
			err = conn.Ping(probe)
			cancel()
			if err != nil {
				return err
			}
		}
	}
}
