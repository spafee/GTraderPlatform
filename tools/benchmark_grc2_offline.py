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
ROUTE_HISTORY_FIELDS = (
    "ready_submit", "ready_queue", "ready_service", "ready_fsync", "ready_observe",
    "claim_submit", "claim_queue", "claim_service", "claim_fsync", "claim_observe",
    "backpressure_submit", "batch_ack",
)
ROUTE_HISTORY_SAMPLE = re.compile(
    r"grc2_route_history_ns seed_pairs=(\d+)"
    + "".join(rf" {field}=(\d+)" for field in ROUTE_HISTORY_FIELDS)
)
RETAINED_ROUTE_HISTORY_FIELDS = (
    "ready_owner_submit", "ready_queue", "ready_service", "ready_fsync",
    "claim_owner_submit", "claim_queue", "claim_service", "claim_fsync",
    "claim_rotation", "claim_rotation_seal", "claim_rotation_recover",
    "claim_rotation_finalize",
)
RETAINED_ROUTE_HISTORY_METRIC_FIELDS = (
    "ready_gro2_pread_calls", "ready_gro2_bytes",
    "ready_gro2_archive_validation_ns", "ready_gro2_archive_hash_ns",
    "ready_gro2_cut_store_verify_ns",
    "ready_gro2_archive_compare_bytes", "ready_gro2_archive_compare_ns", "claim_gro2_pread_calls",
    "claim_gro2_bytes", "claim_gro2_archive_validation_ns",
    "claim_gro2_archive_hash_ns", "claim_gro2_cut_store_verify_ns",
    "claim_gro2_archive_compare_bytes", "claim_gro2_archive_compare_ns",
    "fixture_maxrss_bytes",
)
RETAINED_SAMPLE_KEYS = (
    "seed_pairs",
    "archive_segment_frames",
    "retained_history_bytes",
    "retained_archive_segments",
    "fixture_maxrss_bytes",
    "ready_gro2_pread_calls",
    "ready_gro2_bytes",
    "ready_gro2_archive_validation_ns",
    "ready_gro2_archive_hash_ns",
    "ready_gro2_cut_store_verify_ns",
    "ready_gro2_archive_compare_bytes", "ready_gro2_archive_compare_ns",
    "ready_owner_submit",
    "ready_queue",
    "ready_service",
    "ready_fsync",
    "claim_gro2_pread_calls",
    "claim_gro2_bytes",
    "claim_gro2_archive_validation_ns",
    "claim_gro2_archive_hash_ns",
    "claim_gro2_cut_store_verify_ns",
    "claim_gro2_archive_compare_bytes", "claim_gro2_archive_compare_ns",
    "claim_owner_submit",
    "claim_queue",
    "claim_service",
    "claim_fsync",
    "claim_rotation",
    "claim_rotation_seal",
    "claim_rotation_recover",
    "claim_rotation_finalize",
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
QUERY_SAMPLE = re.compile(r"verified_correction_query_sample_ns (\d+)")
RISK_SAMPLE = re.compile(r"grc2_risk_latency_ns ([a-z_]+)=(\d+)")


def parse_sample(stderr: str) -> dict[str, int]:
    match = SAMPLE.fullmatch(stderr.strip())
    if match is None:
        raise ValueError("expected one complete seven-phase latency line")
    sample = dict(zip(FIELDS, (int(value) for value in match.groups())))
    if not 0 < sample["gateway_only"] <= sample["gateway"]:
        raise ValueError("gateway-only interval must fit within gateway interval")
    return sample


def parse_route_history_sample(stderr: str, expected_pairs: int) -> dict[str, int]:
    match = ROUTE_HISTORY_SAMPLE.fullmatch(stderr.strip())
    if match is None or int(match[1]) != expected_pairs:
        raise ValueError("expected one complete route sample for the requested history")
    sample = dict(zip(ROUTE_HISTORY_FIELDS, (int(value) for value in match.groups()[1:])))
    batch = sample["batch_ack"]
    worker_round_trips = [
        sum(sample[f"{kind}_{phase}"] for phase in ("queue", "service", "observe"))
        for kind in ("ready", "claim")
    ]
    backpressure = sample["backpressure_submit"]
    if (batch <= 0 or sample["claim_queue"] < sample["ready_service"] + backpressure
            or sample["ready_queue"] < sample["claim_submit"] + backpressure
            or any(sample[f"{kind}_fsync"] > sample[f"{kind}_service"]
                   for kind in ("ready", "claim"))
            or max(*worker_round_trips, sample["ready_submit"],
                   sample["claim_submit"], backpressure) > batch):
        raise ValueError("phase intervals must respect the paused route batch order")
    return sample


def parse_archived_retained_sample(
    stderr: str, expected_pairs: int, expected_archive_frames: int,
) -> tuple[str, dict[str, int]]:
    """Import either historical v5 layout without fabricating absent timings."""
    fields = RETAINED_SAMPLE_KEYS
    comparisons = {key for key in fields if "_compare_" in key}
    costs = {key for key in fields if key.endswith(("_validation_ns", "_hash_ns", "_verify_ns"))}
    phases = {key for key in fields if key.startswith("claim_rotation_")}
    for layout, omitted in (("v5-rotation", costs | comparisons), ("v5-cost", phases | comparisons),
                            ("v6", comparisons), ("v7", set())):
        keys = [key for key in fields if key not in omitted]
        pattern = "grc2_retained_route_history_ns" + "".join(
            rf" {key}=(\d+)" for key in keys)
        match = re.fullmatch(pattern, stderr.strip())
        if match:
            data = dict(zip(keys, map(int, match.groups())))
            if (data.pop("seed_pairs") != expected_pairs or
                    data.pop("archive_segment_frames") != expected_archive_frames):
                raise ValueError("unexpected retained sample geometry")
            _validate_retained_sample(data, expected_pairs, expected_archive_frames)
            return layout, data
    raise ValueError("unknown retained sample layout")


def parse_retained_route_history_sample(
    stderr: str, expected_pairs: int, expected_archive_frames: int,
) -> dict[str, int]:
    layout, sample = parse_archived_retained_sample(stderr, expected_pairs, expected_archive_frames)
    if layout != "v7":
        raise ValueError("current fixture must emit all retained route timing fields")
    return sample


def _validate_retained_sample(sample: dict[str, int], expected_pairs: int,
                              expected_archive_frames: int) -> None:
    history_frames = 2 * expected_pairs + 2
    expected_bytes = history_frames * 404
    expected_segments = (history_frames - 1) // expected_archive_frames + 1
    for side in ("ready", "claim"):
        prefix = side + "_gro2_archive_"
        compared = sample.get(prefix + "compare_bytes", 0)
        elapsed = sample.get(prefix + "compare_ns", 0)
        if bool(compared) != bool(elapsed) or (
                sample.get(prefix + "hash_ns") == 0 and compared < expected_bytes):
            raise ValueError("incomplete archive comparison evidence")
        if prefix + "hash_ns" in sample and (
                sample[prefix + "hash_ns"] + elapsed > sample[prefix + "validation_ns"]):
            raise ValueError("archive verification time exceeds inclusive validation")
    if (sample["retained_history_bytes"] != expected_bytes or
            sample["retained_archive_segments"] != expected_segments):
        raise ValueError("retained history bytes or segment count do not match the request")
    if (sample["ready_gro2_bytes"] < expected_bytes or
            sample["claim_gro2_bytes"] < expected_bytes):
        raise ValueError("Ready and Claim reads must cover the retained history prefix")
    if "claim_rotation_seal" in sample:
        phases = [sample["claim_rotation_" + phase] for phase in ("seal", "recover", "finalize")]
        if min(phases) <= 0 or sum(phases) != sample["claim_rotation"]:
            raise ValueError("rotation phases must sum to total rotation time")
    if (sample["fixture_maxrss_bytes"] <= 0
            or sample["ready_gro2_pread_calls"] <= 0 or sample["ready_gro2_bytes"] <= 0
            or sample["claim_gro2_pread_calls"] <= 0 or sample["claim_gro2_bytes"] <= 0
            or any(sample[field] <= 0 for field in (
                "ready_gro2_archive_validation_ns", "ready_gro2_archive_hash_ns",
                "ready_gro2_cut_store_verify_ns", "claim_gro2_archive_validation_ns",
                "claim_gro2_archive_hash_ns", "claim_gro2_cut_store_verify_ns") if field in sample and not field.endswith("_hash_ns"))
            or sample["ready_owner_submit"] <= 0 or sample["claim_owner_submit"] <= 0
            or not 0 < sample["ready_fsync"] <= sample["ready_service"]
            or sample["claim_fsync"] <= 0 or sample["claim_rotation"] <= 0
            or sample["claim_fsync"] + sample["claim_rotation"] > sample["claim_service"]):
        raise ValueError("append fsync and rotation must fit within worker service")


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


def parse_query_samples(stderr: str, expected_samples: int) -> list[int]:
    samples = []
    for line in stderr.splitlines():
        if not line.startswith("verified_correction_query_sample_ns"):
            continue
        match = QUERY_SAMPLE.fullmatch(line)
        if match is None:
            raise ValueError(f"invalid position query sample: {line}")
        samples.append(int(match[1]))
    if len(samples) != expected_samples:
        raise ValueError(f"expected {expected_samples} position query samples, got {len(samples)}")
    return samples


def nearest_rank(values: list[int], quantile: float) -> int:
    if not values or not 0 < quantile <= 1:
        raise ValueError("nonempty values and quantile in (0,1] required")
    ordered = sorted(values)
    return ordered[math.ceil(len(ordered) * quantile) - 1]


def run_fixture(binary: Path, scenario: str, fixture_args: list[str],
                history_pairs: int | None = None,
                archive_segment_frames: int | None = None) -> dict[str, int] | list[int]:
    environment = dict(os.environ)
    for key in (
        "GTRADER_TRACE_HOT_PATH", "GTRADER_TRACE_HOT_PATH_INJECT_IO",
        "GTRADER_TRACE_DURABLE_RISK", "GTRADER_TRACE_INJECT_RISK_IO",
        "GTRADER_SPSC_TRACE_WINDOW", "GTRADER_SPSC_TRACE_INJECT_IO",
        "GTRADER_GRC2_LATENCY_REPORT", "GTRADER_MEASURE_RISK_OWNER_LATENCY",
    ):
        environment.pop(key, None)
    if scenario == "position-query":
        fixture_args = ["position-query"]
        environment["GTRADER_TRACE_DURABLE_RISK"] = "1"
        environment["GTRADER_REPORT_QUERY_SAMPLES"] = "1"
    elif scenario == "route-history":
        fixture_args = ["route-history", str(history_pairs)]
    elif scenario == "route-retained-history":
        fixture_args = [scenario, str(history_pairs), str(archive_segment_frames)]
    else:
        measurement = ("GTRADER_GRC2_LATENCY_REPORT" if scenario == "route"
                       else "GTRADER_MEASURE_RISK_OWNER_LATENCY")
        environment[measurement] = "1"
    result = subprocess.run(
        [str(binary), *fixture_args], env=environment, capture_output=True, text=True,
        check=False, timeout=30,
    )
    if result.returncode != 0:
        raise RuntimeError(f"fixture exit {result.returncode}: {result.stderr[-2000:]}")
    if scenario == "position-query":
        return parse_query_samples(result.stderr, 10_000)
    if scenario == "route-history":
        return parse_route_history_sample(result.stderr, history_pairs)
    if scenario == "route-retained-history":
        return parse_retained_route_history_sample(
            result.stderr, history_pairs, archive_segment_frames)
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
                  fixture_args: list[str] | None = None,
                  history_pairs: int | None = None,
                  archive_segment_frames: int | None = None) -> dict[str, object]:
    if warmup < 0 or runs < 1:
        raise ValueError("warmup must be nonnegative and runs must be positive")
    if not binary.is_file():
        raise ValueError(f"fixture binary does not exist: {binary}")
    arguments = fixture_args or []
    if archive_segment_frames is not None and scenario != "route-retained-history":
        raise ValueError("archive segment frames require route-retained-history")
    if scenario in {"route-history", "route-retained-history"}:
        if history_pairs is None or not 0 <= history_pairs <= 50_000 or arguments:
            raise ValueError(f"{scenario} requires 0 to 50000 history pairs and no fixture args")
        if scenario == "route-retained-history":
            if archive_segment_frames is None or not 4 <= archive_segment_frames <= 16_384:
                raise ValueError("route-retained-history requires 4 to 16384 archive segment frames")
            fields = RETAINED_ROUTE_HISTORY_METRIC_FIELDS + RETAINED_ROUTE_HISTORY_FIELDS
        else:
            fields = ROUTE_HISTORY_FIELDS
    else:
        if history_pairs is not None:
            raise ValueError("history pairs require a route history scenario")
        fields = (FIELDS if scenario == "route" else
                  ["verified_correction_query_owner"] if scenario == "position-query" else
                  RISK_PHASES[scenario])
    binary_digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    for _ in range(warmup):
        run_fixture(binary, scenario, arguments, history_pairs, archive_segment_frames)
    load_before = os.getloadavg() if hasattr(os, "getloadavg") else None
    cpu_before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter_ns()
    samples = [run_fixture(binary, scenario, arguments, history_pairs, archive_segment_frames)
               for _ in range(runs)]
    elapsed_ns = time.perf_counter_ns() - start
    cpu_after = resource.getrusage(resource.RUSAGE_CHILDREN)
    load_after = os.getloadavg() if hasattr(os, "getloadavg") else None
    if scenario == "position-query":
        raw_query_samples = [value for run_sample in samples for value in run_sample]
        fields = ["verified_correction_query_owner"]
        latency_values = {fields[0]: raw_query_samples}
    else:
        latency_values = {field: [sample[field] for sample in samples] for field in fields}
    latencies = {
        field: {
            "p50": nearest_rank(latency_values[field], 0.50),
            "p99": nearest_rank(latency_values[field], 0.99),
            "p99_9": nearest_rank(latency_values[field], 0.999),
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
        "samples_ns": (raw_query_samples if scenario == "position-query" else samples),
    }
    if scenario == "route-history":
        report.update(
            schema="gtrader-grc2-route-history-benchmark-v1",
            scenario=scenario,
            history_pairs=history_pairs,
            seed_frames=2 * history_pairs,
            request_slots=2,
            completion_slots=1,
            ack_window_equivalent_pairs_per_second=(
                runs * 1_000_000_000 / sum(sample["batch_ack"] for sample in samples)
            ),
        )
    elif scenario == "route-retained-history":
        report["latency_ns"] = {
            field: latencies[field] for field in RETAINED_ROUTE_HISTORY_FIELDS
        }
        report["metrics"] = {
            field: latencies[field] for field in RETAINED_ROUTE_HISTORY_METRIC_FIELDS
        }
        report["samples"] = samples
        del report["samples_ns"]
        report.update(
            schema="gtrader-grc2-retained-route-history-benchmark-v7",
            scenario=scenario,
            history_pairs=history_pairs,
            archived_frames=2 * history_pairs + 2,
            retained_history_bytes=(2 * history_pairs + 2) * 404,
            archive_segment_frames=archive_segment_frames,
            active_segment_frames=4,
            retained_archive_segments=(
                (2 * history_pairs + 2 - 1) // archive_segment_frames + 1
            ),
            temporary_directory="/tmp",
            worker_service_equivalent_pairs_per_second=(
                runs * 1_000_000_000
                / sum(sample["ready_service"] + sample["claim_service"] for sample in samples)
            ),
        )
    elif scenario != "route":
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
    parser.add_argument("--scenario", choices=[
        "route", "route-history", "route-retained-history", "position-query", *RISK_PHASES,
    ], default="route")
    parser.add_argument("--history-pairs", type=int)
    parser.add_argument("--archive-segment-frames", type=int)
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
                               args.scenario, args.fixture_arg, args.history_pairs,
                               args.archive_segment_frames)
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
