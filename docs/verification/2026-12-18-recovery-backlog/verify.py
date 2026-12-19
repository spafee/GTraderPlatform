"""Recompute slot and acknowledgement bounds from the paired Linux runs."""
from collections import Counter
import csv
from pathlib import Path
from statistics import median

root = Path(__file__).resolve().parent
all_rows = []
for machine in ("4", "5"):
    for variant in ("baseline", "candidate"):
        with (root / f"{variant}-{machine}.csv").open() as f:
            data = [{k: int(v) for k, v in row.items()} for row in csv.DictReader(f)]
        cases = [(n, 4096) for n in (2, 1024, 1168, 1170, 1172, 16384)]
        cases += [(16384, c) for c in (24575, 24576, 24581, 32768, 32769, 57343,
                                      57344, 57348, 57349, 65536)]
        expected = [(n, c, i) for n, c in cases for i in (1, 2, 3)]
        expected += [(16384, c, 4) for c in (24576, 32769, 57349)]
        assert [(r["orders"], r["capacity"], r["trial"]) for r in data] == expected
        for row in data:
            n, c = row["orders"], row["capacity"]
            physical = 2*n if variant == "baseline" else 0
            minimum = physical + 3*(n//2)
            admitted = minimum <= c
            new_order = admitted and c >= minimum+5 and c > 2*n
            assert row["minimum"] == minimum
            assert row["pending"] == (2*n if admitted else 0)
            assert row["queued"] == (physical if admitted else 0)
            assert row["protected"] == (3*(n//2) if admitted else 0)
            assert row["status"] == (0 if admitted else 6)
            assert row["verified"] == (2*n+1 if row["trial"] == 4 and admitted else 0)
            assert row["ready_us"] >= row["restore_us"] > 0
            assert row["peak_rss"] > 0
            if new_order:
                assert row["new_order_us"] >= row["ready_us"]
            else:
                assert row["new_order_us"] == -1
        all_rows.extend(data)
        for cap in (32769, 57349):
            subset = [r for r in data if r["capacity"] == cap and r["trial"] <= 3]
            if subset[0]["status"] == 0:
                print(machine, variant, cap, "median new us", median(r["new_order_us"] for r in subset),
                      "max", max(r["new_order_us"] for r in subset),
                      "median KiB", median(r["peak_rss"] for r in subset))
print("runs", len(all_rows), "status", Counter(r["status"] for r in all_rows),
      "reopened facts", sum(r["verified"] for r in all_rows))
