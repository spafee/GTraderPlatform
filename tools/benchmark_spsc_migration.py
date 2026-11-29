#!/usr/bin/env python3
"""Measure the same offline SPSC fixtures before and after consumer migration."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import resource
import subprocess
import sys
import tempfile
import time

FIELDS = ("scenario", "capacity", "iterations", "transport_ns",
          "durable_ns", "gateway_ns", "allocations")
TIMINGS = ("transport_ns", "durable_ns", "gateway_ns")


def parse_sample(line: str, scenario: str, capacity: int) -> dict:
    try:
        sample = json.loads(line)
    except (ValueError, TypeError) as error:
        raise ValueError("expected one JSON fixture sample") from error
    if not isinstance(sample, dict) or set(sample) != set(FIELDS):
        raise ValueError("fixture sample has missing or extra fields")
    if sample["scenario"] != scenario or sample["capacity"] != capacity:
        raise ValueError("fixture identity differs from request")
    for key in FIELDS[1:-1]:
        if type(sample[key]) is not int or sample[key] < 0:
            raise ValueError(f"invalid {key}")
    if sample["allocations"] is not None and (
            type(sample["allocations"]) is not int or sample["allocations"] < 0):
        raise ValueError("invalid allocations")
    if scenario == "bridge" and sample["allocations"] is None:
        raise ValueError("bridge fixture must count owner allocations")
    if sample["iterations"] < 1 or capacity < 1:
        raise ValueError("iterations and capacity must be positive")
    return sample


def nearest_rank(values: list[int], quantile: float) -> int:
    if not values or not 0 < quantile <= 1:
        raise ValueError("nonempty values and quantile in (0,1] required")
    ordered = sorted(values)
    return ordered[math.ceil(len(ordered) * quantile) - 1]


def run_fixture(binary: Path, scenario: str, capacity: int,
                iterations: int) -> dict:
    result = subprocess.run(
        [str(binary), "--scenario", scenario, "--capacity", str(capacity),
         "--iterations", str(iterations)],
        capture_output=True, text=True, check=False, timeout=90,
    )
    if result.returncode:
        raise RuntimeError(f"fixture exit {result.returncode}: {result.stderr[-1000:]}")
    sample = parse_sample(result.stdout, scenario, capacity)
    if sample["iterations"] != iterations:
        raise ValueError("fixture iteration count differs from request")
    return sample


def host_metadata() -> dict:
    numa = Path("/sys/devices/system/node/online")
    return {
        "os": platform.system(), "release": platform.release(),
        "architecture": platform.machine(), "processor": platform.processor(),
        "logical_cpus": os.cpu_count(),
        "numa_nodes_online": numa.read_text().strip() if numa.exists()
        else "unavailable",
    }


def create_report(binary: Path, scenario: str, capacity: int,
                  iterations: int, warmup: int, runs: int) -> dict:
    if not binary.is_file() or scenario not in ("bridge", "grc1_claim"):
        raise ValueError("binary or scenario invalid")
    if capacity < 1 or iterations < 1 or warmup < 0 or runs < 1:
        raise ValueError("capacity, iterations and runs must be positive")
    digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    for _ in range(warmup):
        run_fixture(binary, scenario, capacity, iterations)
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter_ns()
    samples = [run_fixture(binary, scenario, capacity, iterations)
               for _ in range(runs)]
    elapsed = time.perf_counter_ns() - start
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    return {
        "schema": "gtrader-spsc-migration-benchmark-v1",
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "binary_path": str(binary.resolve()), "binary_sha256": digest,
        "host": host_metadata(), "scenario": scenario, "capacity": capacity,
        "iterations_per_run": iterations, "warmup_runs": warmup,
        "measured_runs": runs, "elapsed_seconds": elapsed / 1e9,
        "fixture_operations_per_second": runs * iterations * 1e9 / elapsed,
        "child_cpu_user_seconds": after.ru_utime - before.ru_utime,
        "child_cpu_system_seconds": after.ru_stime - before.ru_stime,
        "latency_ns": {key: {
            "p50": nearest_rank([s[key] for s in samples], .5),
            "p99": nearest_rank([s[key] for s in samples], .99),
            "p99_9": nearest_rank([s[key] for s in samples], .999),
        } for key in TIMINGS},
        "allocation_count": (sum(s["allocations"] for s in samples)
                             if all(s["allocations"] is not None
                                    for s in samples) else "unavailable"),
        "metric_semantics": (
            "bridge publish plus owner take/apply" if scenario == "bridge"
            else "recovered durable claim plus simulated Gateway response; "
                 "the transport interval includes durable wait"
        ),
        "samples": samples,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--scenario", required=True,
                        choices=("bridge", "grc1_claim"))
    parser.add_argument("--capacity", required=True, type=int)
    parser.add_argument("--iterations", type=int, default=1)
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--runs", type=int, default=100)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--build-type", required=True, choices=("Debug", "Release"))
    parser.add_argument("--build-flags", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    if args.output.exists():
        parser.error(f"refusing to overwrite {args.output}")
    temporary = None
    try:
        report = create_report(args.binary, args.scenario, args.capacity,
                               args.iterations, args.warmup, args.runs)
        report["compiler"] = args.compiler
        report["build_type"] = args.build_type
        report["build_flags"] = args.build_flags
        report["invocation"] = [str(args.binary), "--scenario", args.scenario,
                                "--capacity", str(args.capacity), "--iterations",
                                str(args.iterations)]
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(
                mode="w", encoding="utf-8", dir=args.output.parent,
                prefix=f".{args.output.name}.", suffix=".tmp",
                delete=False) as stream:
            temporary = Path(stream.name)
            json.dump(report, stream, separators=(",", ":"))
            stream.write("\n")
        os.link(temporary, args.output)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(f"SPSC benchmark failed: {error}", file=sys.stderr)
        return 1
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
    print(f"SPSC benchmark wrote {args.output} ({args.runs} runs)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
