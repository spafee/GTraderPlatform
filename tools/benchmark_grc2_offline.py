#!/usr/bin/env python3
"""Sample offline GRC2 route and durable Risk owner fixtures."""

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
RISK_PHASES = {
    "fill": (
        "live_fill_enqueue", "live_fill_owner", "live_fill_query",
    ),
    "cancel": (
        "live_cancel_enqueue", "live_cancel_submit", "live_cancel_apply",
    ),
    "correction": (
        "live_correction_enqueue", "live_correction_submit",
        "live_correction_complete", "live_correction_query",
    ),
}
RISK_SAMPLE = re.compile(r"grc2_risk_latency_ns ([a-z_]+)=(\d+)")


def parse_sample(stderr: str) -> dict[str, int]:
    match = SAMPLE.fullmatch(stderr.strip())
    if match is None:
        raise ValueError("expected one complete seven-phase latency line")
    sample = dict(zip(FIELDS, (int(value) for value in match.groups())))
    if not 0 < sample["gateway_only"] <= sample["gateway"]:
        raise ValueError("gateway-only interval must fit within gateway interval")
    return sample


def parse_risk_sample(stderr: str, scenario: str) -> dict[str, int]:
    fields = RISK_PHASES[scenario]
    sample = {}
    for line in stderr.splitlines():
        if not line.startswith("grc2_risk_latency_ns"):
            continue
        match = RISK_SAMPLE.fullmatch(line)
        if match is None or match[1] not in fields or match[1] in sample:
            raise ValueError(f"unexpected {scenario} latency phase: {line}")
        sample[match[1]] = int(match[2])
    if sample.keys() != set(fields):
        raise ValueError(f"expected exactly these {scenario} latency phases: {fields}")
    if sample[fields[0]] > sample[fields[1]]:
        raise ValueError(f"{scenario} enqueue interval exceeds the enclosing interval")
    return sample


def nearest_rank(values: list[int], quantile: float) -> int:
    if not values or not 0 < quantile <= 1:
        raise ValueError("nonempty values and quantile in (0,1] required")
    ordered = sorted(values)
    return ordered[math.ceil(len(ordered) * quantile) - 1]


def run_fixture(binary: Path, scenario: str, fixture_args: list[str]) -> dict[str, int]:
    environment = dict(os.environ)
    for key in (
        "GTRADER_TRACE_HOT_PATH", "GTRADER_TRACE_HOT_PATH_INJECT_IO",
        "GTRADER_TRACE_DURABLE_RISK", "GTRADER_TRACE_INJECT_RISK_IO",
        "GTRADER_SPSC_TRACE_WINDOW", "GTRADER_SPSC_TRACE_INJECT_IO",
        "GTRADER_GRC2_LATENCY_REPORT", "GTRADER_MEASURE_RISK_OWNER_LATENCY",
    ):
        environment.pop(key, None)
    measurement = ("GTRADER_GRC2_LATENCY_REPORT" if scenario == "route"
                   else "GTRADER_MEASURE_RISK_OWNER_LATENCY")
    environment[measurement] = "1"
    result = subprocess.run(
        [str(binary), *fixture_args], env=environment, capture_output=True, text=True,
        check=False, timeout=30,
    )
    if result.returncode != 0:
        raise RuntimeError(f"fixture exit {result.returncode}: {result.stderr[-2000:]}")
    return (parse_sample(result.stderr) if scenario == "route"
            else parse_risk_sample(result.stderr, scenario))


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


def create_report(binary: Path, warmup: int, runs: int, scenario: str = "route",
                  fixture_args: list[str] | None = None) -> dict[str, object]:
    if warmup < 0 or runs < 1:
        raise ValueError("warmup must be nonnegative and runs must be positive")
    if not binary.is_file():
        raise ValueError(f"fixture binary does not exist: {binary}")
    arguments = fixture_args or []
    fields = FIELDS if scenario == "route" else RISK_PHASES[scenario]
    binary_digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    for _ in range(warmup):
        run_fixture(binary, scenario, arguments)
    load_before = os.getloadavg() if hasattr(os, "getloadavg") else None
    cpu_before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter_ns()
    samples = [run_fixture(binary, scenario, arguments) for _ in range(runs)]
    elapsed_ns = time.perf_counter_ns() - start
    cpu_after = resource.getrusage(resource.RUSAGE_CHILDREN)
    load_after = os.getloadavg() if hasattr(os, "getloadavg") else None
    latencies = {
        field: {
            "p50": nearest_rank([sample[field] for sample in samples], 0.50),
            "p99": nearest_rank([sample[field] for sample in samples], 0.99),
            "p99_9": nearest_rank([sample[field] for sample in samples], 0.999),
        }
        for field in fields
    }
    report = {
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
    if scenario != "route":
        report.update(
            schema="gtrader-grc2-durable-risk-benchmark-v1",
            scenario=scenario,
            fixture_args=arguments,
            network="in_process_simulation",
        )
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--scenario", choices=["route", *RISK_PHASES], default="route")
    parser.add_argument("--fixture-arg", action="append", default=[])
    parser.add_argument("--warmup", type=int, default=10)
    parser.add_argument("--runs", type=int, default=1000)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.output.exists():
        parser.error(f"refusing to overwrite existing report: {args.output}")
    temp_path = None
    try:
        report = create_report(args.binary, args.warmup, args.runs,
                               args.scenario, args.fixture_arg)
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
