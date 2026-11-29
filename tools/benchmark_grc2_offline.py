#!/usr/bin/env python3
"""Sample the existing offline GRC2 route fixture without live orders."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import resource
import subprocess
import sys
import tempfile
import time


FIELDS = (
    "projection", "grc2_submit", "grc2_completion",
    "submit", "ready", "gateway", "gateway_only",
)
SAMPLE = re.compile(
    r"grc2_route_latency_ns "
    + " ".join(rf"{field}=(\d+)" for field in FIELDS)
)


def parse_sample(stderr: str) -> dict[str, int]:
    match = SAMPLE.fullmatch(stderr.strip())
    if match is None:
        raise ValueError("expected one complete seven-phase latency line")
    sample = dict(zip(FIELDS, (int(value) for value in match.groups())))
    if not 0 < sample["gateway_only"] <= sample["gateway"]:
        raise ValueError("gateway-only interval must fit within gateway interval")
    return sample


def nearest_rank(values: list[int], quantile: float) -> int:
    if not values or not 0 < quantile <= 1:
        raise ValueError("nonempty values and quantile in (0,1] required")
    ordered = sorted(values)
    return ordered[math.ceil(len(ordered) * quantile) - 1]


def run_fixture(binary: Path) -> dict[str, int]:
    environment = dict(os.environ)
    environment["GTRADER_GRC2_LATENCY_REPORT"] = "1"
    environment.pop("GTRADER_TRACE_HOT_PATH", None)
    environment.pop("GTRADER_TRACE_HOT_PATH_INJECT_IO", None)
    result = subprocess.run(
        [str(binary)], env=environment, capture_output=True, text=True,
        check=False, timeout=30,
    )
    if result.returncode != 0:
        raise RuntimeError(f"fixture exit {result.returncode}: {result.stderr[-2000:]}")
    return parse_sample(result.stderr)


def host_metadata() -> dict[str, object]:
    metadata: dict[str, object] = {
        "os": platform.system(),
        "os_release": platform.release(),
        "architecture": platform.machine(),
        "processor": platform.processor() or "unavailable",
        "logical_cpus": os.cpu_count(),
    }
    if hasattr(os, "sched_getaffinity"):
        metadata["affinity_logical_cpus"] = len(os.sched_getaffinity(0))
    else:
        metadata["affinity_logical_cpus"] = "unavailable"
    numa = Path("/sys/devices/system/node/online")
    metadata["numa_nodes_online"] = (
        numa.read_text().strip() if numa.exists() else "unavailable"
    )
    return metadata


def create_report(binary: Path, warmup: int, runs: int) -> dict[str, object]:
    if warmup < 0 or runs < 1:
        raise ValueError("warmup must be nonnegative and runs must be positive")
    if not binary.is_file():
        raise ValueError(f"fixture binary does not exist: {binary}")
    binary_digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    for _ in range(warmup):
        run_fixture(binary)
    load_before = os.getloadavg() if hasattr(os, "getloadavg") else None
    cpu_before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter_ns()
    samples = [run_fixture(binary) for _ in range(runs)]
    elapsed_ns = time.perf_counter_ns() - start
    cpu_after = resource.getrusage(resource.RUSAGE_CHILDREN)
    load_after = os.getloadavg() if hasattr(os, "getloadavg") else None
    latencies = {
        field: {
            "p50": nearest_rank([sample[field] for sample in samples], 0.50),
            "p99": nearest_rank([sample[field] for sample in samples], 0.99),
            "p99_9": nearest_rank([sample[field] for sample in samples], 0.999),
        }
        for field in FIELDS
    }
    return {
        "schema": "gtrader-grc2-offline-benchmark-v2",
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "binary_path": str(binary.resolve()),
        "binary_sha256": binary_digest,
        "host": host_metadata(),
        "warmup_runs": warmup,
        "measured_runs": runs,
        "elapsed_seconds": elapsed_ns / 1_000_000_000,
        "fixture_runs_per_second": runs * 1_000_000_000 / elapsed_ns,
        "child_cpu_user_seconds": cpu_after.ru_utime - cpu_before.ru_utime,
        "child_cpu_system_seconds": cpu_after.ru_stime - cpu_before.ru_stime,
        "load_average_before": load_before,
        "load_average_after": load_after,
        "latency_ns": latencies,
        "samples_ns": samples,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--warmup", type=int, default=10)
    parser.add_argument("--runs", type=int, default=1000)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.output.exists():
        parser.error(f"refusing to overwrite existing report: {args.output}")
    temp_path = None
    try:
        report = create_report(args.binary, args.warmup, args.runs)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=args.output.parent,
            prefix=f".{args.output.name}.", suffix=".tmp", delete=False,
        ) as stream:
            temp_path = Path(stream.name)
            json.dump(report, stream, separators=(",", ":"))
            stream.write("\n")
        os.link(temp_path, args.output)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(f"GRC2 benchmark failed: {error}", file=sys.stderr)
        return 1
    finally:
        if temp_path is not None:
            temp_path.unlink(missing_ok=True)
    print(f"GRC2 benchmark wrote {args.output} ({args.runs} measured runs)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
