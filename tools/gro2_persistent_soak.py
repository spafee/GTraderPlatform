#!/usr/bin/env python3
"""Run and sample the offline persistent GRO2 worker soak fixture."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import selectors
import subprocess
import time


def run_metadata(command: list[str]) -> str:
    try:
        return subprocess.run(command, check=True, capture_output=True,
                              text=True, timeout=10).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return "unavailable"


def git_diff_sha256() -> str:
    digest = hashlib.sha256()
    result = subprocess.run(["git", "diff", "--binary", "HEAD", "--",
                             "CMakeLists.txt", "applications", "tests", "tools"],
                            capture_output=True, check=False)
    digest.update(result.stdout)
    untracked = subprocess.run(["git", "ls-files", "--others", "--exclude-standard", "-z"],
                               capture_output=True, check=False)
    for name in sorted(filter(None, untracked.stdout.decode().split("\0"))):
        if not (name == "CMakeLists.txt" or name.startswith(
                ("applications/", "tests/", "tools/"))):
            continue
        if "__pycache__" in Path(name).parts or name.endswith(".pyc"):
            continue
        path = Path(name)
        digest.update(name.encode())
        digest.update(path.read_bytes())
    return digest.hexdigest()


def rss_bytes(pid: int) -> int | None:
    if platform.system() == "Darwin":
        command = ["ps", "-o", "rss=", "-p", str(pid)]
    elif platform.system() == "Linux":
        status = Path(f"/proc/{pid}/status")
        if not status.exists():
            return None
        for line in status.read_text().splitlines():
            if line.startswith("VmRSS:"):
                return int(line.split()[1]) * 1024
        return None
    else:
        return None
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    try:
        return int(result.stdout.strip()) * 1024 if result.returncode == 0 else None
    except ValueError:
        return None


def run_trial(binary: Path, output: Path, duration: int, rate: int,
              interval: float, storage_cap: int, revision: str,
              build_type: str) -> dict[str, object]:
    expected_pairs = duration * rate
    proc = subprocess.Popen([str(binary), "owner-loop-soak", str(duration), str(rate)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, bufsize=1)
    assert proc.stdout is not None and proc.stderr is not None
    samples_path = output / f"persistent-soak-{duration}s-{rate}pps.jsonl"
    samples: list[dict[str, object]] = []
    latest_completed = 0
    steady_started = False
    deadline = time.monotonic() + duration + 300
    next_rss = time.monotonic()
    stderr = ""
    with samples_path.open("w", encoding="utf-8") as raw:
        with selectors.DefaultSelector() as selector:
            selector.register(proc.stdout, selectors.EVENT_READ)
            while proc.poll() is None:
                now = time.monotonic()
                if now >= deadline:
                    proc.kill()
                    raise TimeoutError(f"soak timed out after {duration + 300}s")
                for key, _ in selector.select(min(0.2, max(0.01, next_rss-now))):
                    line = key.fileobj.readline()
                    if not line:
                        continue
                    record = json.loads(line)
                    if record.get("type") == "steady_start":
                        steady_started = True
                        record["steady_window"] = True
                    elif record.get("type") == "sample":
                        record["steady_window"] = True
                        latest_completed = int(record["completed_pairs"])
                        if int(record["fixture_bytes"]) > storage_cap:
                            proc.kill()
                            raise RuntimeError("fixture storage cap exceeded")
                    raw.write(json.dumps(record, sort_keys=True) + "\n")
                    raw.flush()
                    samples.append(record)
                now = time.monotonic()
                if now >= next_rss and proc.poll() is None:
                    record = {
                        "type": "rss_sample",
                        "utc": datetime.now(timezone.utc).isoformat(),
                        "rss_bytes": rss_bytes(proc.pid),
                        "completed_pairs": latest_completed,
                        "steady_window": steady_started,
                    }
                    raw.write(json.dumps(record, sort_keys=True) + "\n")
                    raw.flush()
                    samples.append(record)
                    next_rss = now + interval
        stderr = proc.stderr.read()
    if proc.wait() != 0:
        raise RuntimeError(f"fixture exited {proc.returncode}: {stderr[-4000:]}")
    completed = [int(s["completed_pairs"]) for s in samples
                 if s.get("type") == "sample"]
    if not steady_started or len(completed) != expected_pairs or completed[-1] != expected_pairs:
        raise RuntimeError(f"incomplete run: {len(completed)} samples, expected {expected_pairs}; {stderr[-1000:]}")
    rss = [int(s["rss_bytes"]) for s in samples
           if s.get("type") == "rss_sample" and s.get("steady_window")
           and s.get("rss_bytes") is not None]
    queue_depths = [int(s["request_depth"])+int(s["completion_depth"])+int(s["unresolved"])
                    for s in samples if s.get("type") == "sample"]
    route_samples = [s for s in samples if s.get("type") == "sample"]
    for sample in route_samples:
        expected_route_bytes = 2 * int(sample["gro2_frame_bytes"])
        if (int(sample["gro2_bytes_written"]) != expected_route_bytes or
                int(sample["gro2_durable_syncs"]) != 2 or
                int(sample["gro2_file_growth_bytes"]) != expected_route_bytes or
                int(sample["gro2_write_measurement_errors"]) != 0):
            raise RuntimeError(
                "GRO2 write attribution mismatch at pair "
                f"{sample['completed_pairs']}: {sample}")
    pair_service = [int(s["ready_service_ns"])+int(s["claim_service_ns"])
                    for s in route_samples]
    midpoint = len(pair_service)//2
    first_service = pair_service[:max(1, midpoint)]
    second_service = pair_service[midpoint:]
    scheduled_lag = [max(0, int(s["elapsed_ms"])-
                         int((int(s["completed_pairs"])-1)*1000/rate))
                     for s in route_samples]
    first_service_median = median(first_service) if first_service else None
    second_service_median = median(second_service) if second_service else None
    report = {
        "duration_seconds": duration,
        "offered_rate_pairs_per_second": rate,
        "expected_and_completed_pairs": expected_pairs,
        "rss_observed_peak_bytes": max(rss) if rss else None,
        "rss_steady_samples": len(rss),
        "rss_first_half_median_bytes": median(rss[:max(1, len(rss)//2)]) if rss else None,
        "rss_second_half_median_bytes": median(rss[len(rss)//2:]) if rss else None,
        "queue_depth_peak": max(queue_depths, default=0),
        "queue_depth_final": queue_depths[-1] if queue_depths else None,
        "route_service_pair_p50_ns": nearest_rank(pair_service, 0.50) if pair_service else None,
        "route_service_pair_p95_ns": nearest_rank(pair_service, 0.95) if pair_service else None,
        "route_service_first_half_median_ns": first_service_median,
        "route_service_second_half_median_ns": second_service_median,
        "route_service_trend": (
            "inconclusive" if first_service_median is None or second_service_median is None else
            "growing" if second_service_median > first_service_median*1.10 else "not_growing"),
        "producer_schedule_lag_peak_ms": max(scheduled_lag, default=None),
        "producer_schedule_lag_final_ms": scheduled_lag[-1] if scheduled_lag else None,
        "fixture_bytes_peak": max((int(s["fixture_bytes"]) for s in samples
                                   if s.get("type") == "sample"), default=None),
        "fixture_bytes_final": next((int(s["fixture_bytes"]) for s in reversed(samples)
                                      if s.get("type") == "sample"), None),
        "gro2_frame_write_calls_total": sum(int(s["gro2_write_calls"])
            for s in route_samples),
        "gro2_frame_bytes_written_total": sum(int(s["gro2_bytes_written"])
            for s in route_samples),
        "gro2_successful_durable_syncs_total": sum(int(s["gro2_durable_syncs"])
            for s in route_samples),
        "gro2_synced_file_growth_bytes_total": sum(int(s["gro2_file_growth_bytes"])
            for s in route_samples),
        "gro2_write_measurement_errors_total": sum(
            int(s["gro2_write_measurement_errors"]) for s in route_samples),
        "gro2_write_attribution_scope": (
            "GRO2 active WAL frame write syscalls and fstat file-size growth "
            "observed after each successful frame fsync; excludes directory, "
            "manifest, metadata, filesystem and device-layer writes"),
        "raw_samples": str(samples_path),
        "stderr": stderr,
        "source_revision": revision,
        "dirty_diff_sha256": git_diff_sha256(),
        "working_tree_status": run_metadata(["git", "status", "--short"]),
        "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
        "os": platform.platform(),
        "compiler": run_metadata(["c++", "--version"]).splitlines()[0],
        "build_type": build_type,
        "sampling_interval_seconds": interval,
        "temporary_storage_cap_bytes": storage_cap,
        "process_rss_is_sampled_not_guaranteed_peak": True,
    }
    return report


def median(values: list[int]) -> int:
    ordered = sorted(values)
    middle = len(ordered)//2
    if len(ordered) % 2:
        return ordered[middle]
    return (ordered[middle-1]+ordered[middle])//2


def nearest_rank(values: list[int], quantile: float) -> int:
    if not values or not 0 < quantile <= 1:
        raise ValueError("values and quantile in (0,1] required")
    ordered = sorted(values)
    index = max(0, int((len(ordered)*quantile)+0.999999999)-1)
    return ordered[index]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--durations", nargs=2, required=True, type=int,
                        metavar=("SHORT_SECONDS", "LONG_SECONDS"))
    parser.add_argument("--rate", required=True, type=int,
                        help="fixed offered route pairs per second")
    parser.add_argument("--sample-interval", type=float, default=1.0)
    parser.add_argument("--storage-cap-bytes", type=int, default=512*1024*1024)
    parser.add_argument("--build-type", default="Debug")
    parser.add_argument("--revision", default=run_metadata(["git", "rev-parse", "HEAD"]))
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    if (len(args.durations) != 2 or args.durations[0] <= 0 or
            args.durations[1] <= args.durations[0] or args.rate <= 0 or
            args.rate > 100 or args.sample_interval <= 0 or
            args.storage_cap_bytes <= 0):
        parser.error("need increasing positive durations, rate in 1..100, and positive bounds")
    reports = [run_trial(binary, args.output_dir, duration, args.rate,
                         args.sample_interval, args.storage_cap_bytes,
                         args.revision, args.build_type)
               for duration in args.durations]
    for report in reports:
        first, second = report["rss_first_half_median_bytes"], report["rss_second_half_median_bytes"]
        if first is None or second is None or report["duration_seconds"] < 300 or report["rss_steady_samples"] < 30:
            report["rss_trend"] = "inconclusive"
        else:
            tolerance = max(2*1024*1024, int(first*0.05))
            report["rss_trend"] = (
                "stable" if abs(second-first) <= tolerance else
                "growing" if second > first else "decreasing")
        report.pop("stderr", None)
    result = {
        "workload": "persistent recovered storage worker, one Ready/Claim pair per offer",
        "host": {"hostname": platform.node(), "logical_cpus": os.cpu_count()},
        "trials": reports,
        "comparison": {
            "same_offered_rate": reports[0]["offered_rate_pairs_per_second"] ==
                                 reports[1]["offered_rate_pairs_per_second"],
            "rss_long_vs_short": ("inconclusive" if
                min(reports[0]["duration_seconds"], reports[1]["duration_seconds"]) < 300 else
                "inconclusive" if reports[0]["rss_observed_peak_bytes"] is None or
                    reports[1]["rss_observed_peak_bytes"] is None else
                "higher" if reports[1]["rss_observed_peak_bytes"] >
                    reports[0]["rss_observed_peak_bytes"] else "not_higher"),
            "route_service_trend": [trial["route_service_trend"] for trial in reports],
        },
        "scope": "bounded offline simulation; does not imply 7x24-hour stability",
    }
    report_path = args.output_dir / "persistent-soak-report.json"
    report_path.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n",
                           encoding="utf-8")
    print(report_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
