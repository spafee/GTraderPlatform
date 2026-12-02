#!/usr/bin/env python3
"""Collect offline Release owner-loop samples from the real simulation fixture."""

import argparse
import csv
import gzip
import math
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys
import time


def percentile(values: list[int], fraction: float) -> int:
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * fraction) - 1)]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--runs", type=int, default=20)
    parser.add_argument("--raw", required=True, type=Path)
    args = parser.parse_args()
    if args.runs < 1 or not args.binary.is_file():
        parser.error("runs must be positive and binary must exist")
    environment = dict(os.environ, GTRADER_MEASURE_OWNER_BOUNDARY="1")
    rows: list[tuple[int, str, int]] = []
    for run in range(args.runs):
        result = subprocess.run([str(args.binary.resolve())], env=environment,
                                capture_output=True, text=True, timeout=60,
                                check=False)
        if result.returncode:
            print(f"run {run} failed: {result.stderr[-1000:]}", file=sys.stderr)
            return 1
        seen = set()
        for line in result.stderr.splitlines():
            if not line.startswith("GTRADER_MEASURE,"):
                continue
            _, metric, raw = line.split(",", 2)
            rows.append((run, metric, int(raw)))
            seen.add(metric)
        required = {"owner_tick_ns", "wall_ack_ns", "wall_gateway_ns",
                    "wall_outbox_to_fill_ns", "cpu_process_ns",
                    "owner_allocations", "tick_calls", "wall_total_ns"}
        if not required <= seen:
            print(f"run {run} missing metrics: {required-seen}", file=sys.stderr)
            return 1
    args.raw.parent.mkdir(parents=True, exist_ok=True)
    open_raw = gzip.open if args.raw.suffix == ".gz" else Path.open
    with open_raw(args.raw, "wt", newline="") as destination:
        writer = csv.writer(destination)
        writer.writerow(("run", "metric", "value"))
        writer.writerows(rows)
    print(f"system={platform.platform()} python={platform.python_version()} "
          f"runs={args.runs} raw={args.raw} timestamp_utc="
          f"{time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())}")
    for metric in ("owner_tick_ns", "wall_ack_ns", "wall_gateway_ns",
                   "wall_outbox_to_fill_ns"):
        values = [value for _, name, value in rows if name == metric]
        print(f"{metric}: n={len(values)} p50={percentile(values, .5)} "
              f"p99={percentile(values, .99)} "
              f"p99.9={percentile(values, .999)}")
    per_run = {(run, name): value for run, name, value in rows
               if name != "owner_tick_ns"}
    throughput = [per_run[(run, "tick_calls")] * 1e9 /
                  per_run[(run, "wall_total_ns")] for run in range(args.runs)]
    cpu = [per_run[(run, "cpu_process_ns")] /
           per_run[(run, "wall_total_ns")] for run in range(args.runs)]
    allocations = sum(per_run[(run, "owner_allocations")]
                      for run in range(args.runs))
    print(f"tick_throughput_per_s_median={statistics.median(throughput):.1f} "
          f"process_cpu_wall_ratio_median={statistics.median(cpu):.3f} "
          f"owner_tick_allocations={allocations}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
