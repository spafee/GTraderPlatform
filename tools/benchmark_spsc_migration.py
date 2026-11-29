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
          "durable_ns", "gateway_ns", "gateway_side_ns", "allocations", "publish_ns",
          "take_apply_ns", "batch_elapsed_ns")
TIMINGS = ("transport_ns", "durable_ns", "gateway_ns", "gateway_side_ns", "publish_ns",
           "take_apply_ns")


def parse_sample(line: str, scenario: str, capacity: int) -> dict:
    try:
        sample = json.loads(line)
    except (ValueError, TypeError) as error:
        raise ValueError("expected one JSON fixture sample") from error
    if not isinstance(sample, dict) or set(sample) != set(FIELDS):
        raise ValueError("fixture sample has missing or extra fields")
    if sample["scenario"] != scenario or sample["capacity"] != capacity:
        raise ValueError("fixture identity differs from request")
    for key in ("capacity", "iterations", "transport_ns", "durable_ns",
                "gateway_ns", "gateway_side_ns"):
        if type(sample[key]) is not int or sample[key] < 0:
            raise ValueError(f"invalid {key}")
    if sample["allocations"] is not None and (
            type(sample["allocations"]) is not int or sample["allocations"] < 0):
        raise ValueError("invalid allocations")
    if scenario == "bridge" and sample["allocations"] is None:
        raise ValueError("bridge fixture must count owner allocations")
    if scenario == "bridge":
        if sample["gateway_side_ns"] != 0:
            raise ValueError("bridge has no Gateway claim")
        for key in ("publish_ns", "take_apply_ns", "batch_elapsed_ns"):
            if type(sample[key]) is not int or sample[key] < 0:
                raise ValueError(f"invalid {key}")
        if sample["transport_ns"] != (sample["publish_ns"] +
                                      sample["take_apply_ns"]):
            raise ValueError("transport is not the sum of its two phases")
        if sample["batch_elapsed_ns"] == 0:
            raise ValueError("batch elapsed time must be positive")
    elif sample["gateway_side_ns"] == 0:
        raise ValueError("GRC1 Gateway-side interval is missing")
    elif any(sample[key] is not None for key in
             ("publish_ns", "take_apply_ns", "batch_elapsed_ns")):
        raise ValueError("GRC1 has no in-process bridge batch")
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
    fixture = binary.parent / (
        "gtrader_owned_ingress_bridge_v1_test" if scenario == "bridge"
        else "gtrader_durable_grc1_route_outbox_v1_test"
    )
    if not fixture.is_file():
        raise ValueError(f"measured fixture binary is missing: {fixture}")
    digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    fixture_digest = hashlib.sha256(fixture.read_bytes()).hexdigest()
    for _ in range(warmup):
        run_fixture(binary, scenario, capacity, iterations)
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter_ns()
    samples = [run_fixture(binary, scenario, capacity, iterations)
               for _ in range(runs)]
    elapsed = time.perf_counter_ns() - start
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    latencies = {key: {
        "p50": nearest_rank([s[key] for s in samples], .5),
        "p99": nearest_rank([s[key] for s in samples], .99),
        "p99_9": nearest_rank([s[key] for s in samples], .999),
    } for key in TIMINGS if samples[0][key] is not None}
    batch_rates = ([iterations * 1e9 / s["batch_elapsed_ns"] for s in samples]
                   if scenario == "bridge" else None)
    return {
        "schema": "gtrader-spsc-migration-benchmark-v1",
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "binary_path": str(binary.resolve()), "binary_sha256": digest,
        "fixture_binary_path": str(fixture.resolve()),
        "fixture_binary_sha256": fixture_digest,
        "host": host_metadata(), "scenario": scenario, "capacity": capacity,
        "iterations_per_run": iterations, "warmup_runs": warmup,
        "measured_runs": runs, "elapsed_seconds": elapsed / 1e9,
        "process_fixture_runs_per_second": runs * 1e9 / elapsed,
        "batch_operations_per_second": ({
            "p50": nearest_rank(batch_rates, .5),
            "p99": nearest_rank(batch_rates, .99),
            "p99_9": nearest_rank(batch_rates, .999),
        } if batch_rates is not None else None),
        "child_cpu_user_seconds": after.ru_utime - before.ru_utime,
        "child_cpu_system_seconds": after.ru_stime - before.ru_stime,
        "latency_ns": latencies,
        "latency_ns_per_operation": {
            key: {rank: value / iterations for rank, value in values.items()}
            for key, values in latencies.items()
        },
        "allocation_count": (sum(s["allocations"] for s in samples)
                             if all(s["allocations"] is not None
                                    for s in samples) else "unavailable"),
        "metric_semantics": (
            "bridge in-process successful publish plus owner take/apply; "
            "batch throughput excludes durable setup" if scenario == "bridge"
            else "recovered durable claim plus caller-side remaining Gateway poll; "
                 "separate Gateway-thread successful try_pop interval; "
                 "transport includes durable wait"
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
    parser.add_argument("--source-revision", required=True)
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
        report["source_revision"] = args.source_revision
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
