#!/usr/bin/env python3
"""Compare normal and paused storage under a fixed offline Host group workload."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from benchmark_grc2_offline import host_metadata, nearest_rank


WORKLOAD = (("execution", 7, 2, 1), ("strategy_hot", 8, 64, 2),
            ("strategy_cold", 9, 8, 2))
STAGES = ("dispatch_wait_ns", "completion_ns", "post_dispatch_ns")


def parse_trial(output: str, paused: bool) -> dict:
    trial = json.loads(output)
    if not isinstance(trial, dict):
        raise ValueError("expected a Host group trial object")
    fill_lots = trial.get("execution_fill_lots")
    completed_while_paused = trial.get("strategy_completed_while_paused")
    if (type(fill_lots) is not int or fill_lots != 4
            or type(completed_while_paused) is not int
            or completed_while_paused != (72 if paused else 0)):
        raise ValueError("invalid fill or paused Strategy outcome")
    pause_ns = trial.get("execution_pause_ns")
    if type(pause_ns) is not int or (not 0 < pause_ns < (1 << 63) if paused else pause_ns != 0):
        raise ValueError("invalid Execution storage pause")
    elapsed_ns = trial.get("group_elapsed_ns")
    if type(elapsed_ns) is not int or not 0 < elapsed_ns < (1 << 63):
        raise ValueError("invalid group measurement window")
    overlap = trial.get("strategy_overlapping_execution")
    if (not isinstance(overlap, list) or len(overlap) != 2
            or any(type(value) is not int or value < 0 or value > limit
                   for value, limit in zip(overlap, (64, 8)))
            or (paused and overlap != [64, 8])):
        raise ValueError("invalid Strategy and Execution overlap")
    partitions = trial.get("partitions")
    if not isinstance(partitions, list) or len(partitions) != len(WORKLOAD):
        raise ValueError("expected Execution, hot Strategy and cold Strategy partitions")
    for sample, (_, partition, accepted, visit_gap) in zip(partitions, WORKLOAD):
        if (not isinstance(sample, dict) or type(sample.get("partition")) is not int
                or sample["partition"] != partition or type(sample.get("accepted")) is not int
                or sample["accepted"] != accepted):
            raise ValueError("fixed partition workload did not complete")
        for field, lower, upper in (
            ("elapsed_ns", 1, elapsed_ns), ("max_visit_gap_rounds", 1, visit_gap),
            ("command_queue_high_water", 1 if paused and partition == 7 else 0, 2),
            ("producer_backpressure", 0, None),
            ("owner_backpressure_visits", 1 if paused and partition == 7 else 0, None),
        ):
            value = sample.get(field)
            if type(value) is not int or value < lower or (upper is not None and value > upper):
                raise ValueError(f"invalid {field} for partition {partition}")
        if paused and partition != 7 and sample["elapsed_ns"] > pause_ns:
            raise ValueError(f"partition {partition} ran past the reported pause interval")
        for field in STAGES[:2]:
            values = sample.get(field)
            if (not isinstance(values, list) or len(values) != accepted
                    or any(type(value) is not int or value < 0 for value in values)):
                raise ValueError(f"incomplete {field} for partition {partition}")
        if any(not 0 < completion <= sample["elapsed_ns"] or dispatch > completion
               for dispatch, completion in zip(sample["dispatch_wait_ns"], sample["completion_ns"])):
            raise ValueError(f"invalid interval for partition {partition}")
    return trial


def run_fixture(binary: Path, paused: bool) -> dict:
    scenario = "owner-loop-group-load-paused" if paused else "owner-loop-group-load"
    environment = {key: value for key, value in os.environ.items()
                   if not key.startswith("GTRADER_TRACE_")}
    result = subprocess.run([str(binary), scenario], env=environment, capture_output=True,
                            text=True, check=False, timeout=30)
    if result.returncode:
        raise RuntimeError(f"{scenario} exited {result.returncode}: {result.stderr[-2000:]}")
    return parse_trial(result.stdout, paused)


def summarize(trials: list[dict]) -> list[dict]:
    summary = []
    group_elapsed_ns = sum(trial["group_elapsed_ns"] for trial in trials)
    for index, (name, partition, per_trial, _) in enumerate(WORKLOAD):
        rows = [trial["partitions"][index] for trial in trials]
        completions = len(rows) * per_trial
        intervals = {key: [] for key in STAGES}
        for row in rows:
            intervals["dispatch_wait_ns"].extend(row["dispatch_wait_ns"])
            intervals["completion_ns"].extend(row["completion_ns"])
            intervals["post_dispatch_ns"].extend(
                end - start for start, end in zip(row["dispatch_wait_ns"], row["completion_ns"]))
        entry = dict(role=name, partition=partition, completions=completions,
                     completions_per_second=completions * 1e9 / group_elapsed_ns,
                     active_window_completions_per_second=(
                         completions * 1e9 / sum(row["elapsed_ns"] for row in rows)),
                     max_visit_gap_rounds=max(row["max_visit_gap_rounds"] for row in rows),
                     command_queue_high_water=max(row["command_queue_high_water"] for row in rows),
                     producer_backpressure=sum(row["producer_backpressure"] for row in rows),
                     owner_backpressure_visits=sum(row["owner_backpressure_visits"] for row in rows))
        if index:
            entry["commands_overlapping_execution"] = sum(
                trial["strategy_overlapping_execution"][index - 1] for trial in trials)
        entry.update({key: {"p50": nearest_rank(values, .5), "p99": nearest_rank(values, .99),
                            "p99_9": nearest_rank(values, .999), "max": max(values)}
                      for key, values in intervals.items()})
        summary.append(entry)
    return summary


def create_report(binary: Path, warmup: int, runs: int, *, revision: str,
                  compiler: str, build_type: str, cpu_model: str, filesystem: str) -> dict:
    if warmup < 0 or runs < 1:
        raise ValueError("warmup must be nonnegative and runs must be positive")
    if not binary.is_file():
        raise ValueError(f"fixture binary does not exist: {binary}")
    digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    samples = {"baseline": [], "paused": []}
    for index in range(warmup + runs):
        for paused in (False, True) if index % 2 == 0 else (True, False):
            trial = run_fixture(binary, paused)
            if index >= warmup:
                samples["paused" if paused else "baseline"].append(trial)
    return dict(schema="gtrader-trading-host-group-load-v1",
                timestamp_utc=datetime.now(timezone.utc).isoformat(), source_revision=revision,
                binary_path=str(binary), binary_sha256=digest,
                build={"compiler": compiler, "type": build_type},
                host={**host_metadata(), "cpu_model": cpu_model}, fixture_filesystem=filesystem,
                warmup_pairs=warmup, measured_pairs=runs, owners=2,
                command_queue_capacity=2, owner_visit_budget=1,
                conditions={name: dict(trials=trials, partitions=summarize(trials))
                            for name, trials in samples.items()})


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--warmup", default=2, type=int)
    parser.add_argument("--runs", default=20, type=int)
    parser.add_argument("--source-revision", default="unavailable")
    parser.add_argument("--compiler", default="unavailable")
    parser.add_argument("--build-type", default="unavailable")
    parser.add_argument("--cpu-model", default="unavailable")
    parser.add_argument("--filesystem", default="unavailable", help="filesystem of the fixture WALs")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    if args.output.exists():
        parser.error(f"refusing to overwrite existing report: {args.output}")
    temporary = None
    try:
        report = create_report(args.binary.resolve(), args.warmup, args.runs,
                               revision=args.source_revision, compiler=args.compiler,
                               build_type=args.build_type, cpu_model=args.cpu_model,
                               filesystem=args.filesystem)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=args.output.parent,
                                         prefix=f".{args.output.name}.", delete=False) as stream:
            temporary = Path(stream.name)
            json.dump(report, stream, separators=(",", ":"))
            stream.write("\n")
        os.link(temporary, args.output)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(f"Trading Host group benchmark failed: {error}", file=sys.stderr)
        return 1
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
