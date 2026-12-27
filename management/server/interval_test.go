package main

import (
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
)

// Samples are measured around synthetic quote, admission, submit and fill.
// The interval label names the receipt at the end, not the cause of a spike.
func checkStressIntervals(t *testing.T, dir string, keys []string) {
	t.Helper()
	type stats struct {
		count, sum, samples, peak, late, turn uint64
		maxima                                []uint64
	}
	all := map[string]*stats{}
	for _, key := range keys {
		raw, err := os.ReadFile(filepath.Join(dir, "owner-"+key, "intervals.tsv"))
		if err != nil {
			t.Fatal(err)
		}
		want := map[string]int{"cutoff": 4, "roll": 4, "settle": 4, "publish": 4, "revise": 2}
		var previous uint64
		for _, line := range strings.Split(strings.TrimSpace(string(raw)), "\n") {
			var phase string
			var fills, n, total, peak, late, turn uint64
			if _, err = fmt.Sscan(line, &phase, &fills, &n, &total, &peak, &late, &turn); err != nil || fills < previous || n > fills-previous || peak > total || want[phase] < 1 {
				t.Fatal(key, line, err)
			}
			previous = fills
			want[phase]--
			s := all[phase]
			if s == nil {
				s = &stats{}
				all[phase] = s
			}
			s.count++
			s.samples += n
			s.sum += total
			s.peak = max(s.peak, peak)
			s.late = max(s.late, late)
			s.turn = max(s.turn, turn)
			if n != 0 {
				s.maxima = append(s.maxima, peak)
			}
		}
		for phase, left := range want {
			if left != 0 {
				t.Fatal("missing samples", key, phase, left)
			}
		}
	}
	for _, phase := range []string{"cutoff", "roll", "settle", "publish", "revise"} {
		s := all[phase]
		slices.Sort(s.maxima)
		if s.samples == 0 {
			t.Logf("phase=%s intervals=%d no paced fills", phase, s.count)
			continue
		}
		t.Logf("phase=%s intervals=%d nonempty=%d paced_fills=%d mean_ns=%d p99_interval_peak_ns=%d peak_ns=%d max_lateness_ns=%d max_control_ns=%d", phase, s.count, len(s.maxima), s.samples, s.sum/s.samples, s.maxima[(len(s.maxima)*99-1)/100], s.peak, s.late, s.turn)
	}
	if all["roll"].samples == 0 || all["revise"].samples == 0 {
		t.Fatal("missing paced execution evidence")
	}
}
