package main

import (
	"context"
	"sync/atomic"
	"testing"
	"time"
)

func TestManagementStandby(t *testing.T) {
	db := testDB(t)
	entered := make(chan int, 4)
	var running atomic.Int32
	start := func(id int) func(context.Context) func() {
		return func(ctx context.Context) func() {
			if running.Add(1) != 1 {
				t.Error("overlapping managers")
			}
			entered <- id
			return func() { <-ctx.Done(); running.Add(-1) }
		}
	}
	wait := func(want int) {
		select {
		case got := <-entered:
			if got != want {
				t.Fatalf("active %d want %d", got, want)
			}
		case <-time.After(7 * time.Second):
			t.Fatal("no leader")
		}
	}
	first := electWorkers(t.Context(), db, "control", start(1))
	defer first()
	wait(1)
	next := electWorkers(t.Context(), db, "control", start(2))
	defer next()
	if err := serveLeader(t.Context(), db, "control", func(context.Context) func() { t.Error("second owner"); return func() {} }); err != nil {
		t.Fatal(err)
	}
	calc := make(chan struct{}, 1)
	independent := electWorkers(t.Context(), db, "settlement", func(ctx context.Context) func() { calc <- struct{}{}; return func() { <-ctx.Done() } })
	defer independent()
	select {
	case <-calc:
	case <-time.After(5 * time.Second):
		t.Fatal("control blocked settlement")
	}
	first()
	wait(2)
	next()
	if running.Load() != 0 {
		t.Fatal("workers did not drain")
	}
}
