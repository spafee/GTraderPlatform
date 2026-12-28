package main

import (
	"context"
	"testing"
	"time"
)

func TestAnalyticsExhaustionIsolated(t *testing.T) {
	db := testDB(t)
	ctx, cancel := context.WithTimeout(t.Context(), 5*time.Second)
	defer cancel()
	analytics, err := jobPool(ctx, db, 2)
	if err != nil {
		t.Fatal(err)
	}
	defer analytics.Close()
	for range 2 {
		conn, e := analytics.Acquire(ctx)
		if e != nil {
			t.Fatal(e)
		}
		defer conn.Release()
	}
	if analytics.Stat().AcquiredConns() != analytics.Stat().MaxConns() {
		t.Fatal("fixture not saturated")
	}
	for _, n := range []int32{8, 3} {
		independent, e := jobPool(ctx, db, n)
		if e != nil {
			t.Fatal(e)
		}
		defer independent.Close()
		if e = independent.Ping(ctx); e != nil {
			t.Fatal(e)
		}
		if independent.Stat().MaxConns() != n {
			t.Fatal("bad job budget")
		}
	}
}
