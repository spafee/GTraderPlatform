#!/usr/bin/env python3
"""Run the Linux 24-hour offline test with bounded memory and a single summary."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
import tempfile
import time


MAX_SECONDS = 87120


def launch(command, work, metrics, report):
    # Resolve the executable once. A concurrent rebuild may replace the path
    # between hashing and exec. Run the same open file we measured.
    with command[0].open("rb") as stream:
        digest = hashlib.sha256()
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
        fd = stream.fileno()
        report["binary_sha256"] = digest.hexdigest()
        start = time.monotonic()
        child = subprocess.Popen(command, cwd=work, executable=f"/proc/self/fd/{fd}",
                                 pass_fds=(fd,), stdout=metrics, stderr=subprocess.STDOUT)
        return child, start


def cgroup_headroom(pid, root=Path("/sys/fs/cgroup"), proc=Path("/proc")):
    """Minimum visible hard-limit margin, in MiB. None means no finite limit."""
    groups = (proc / str(pid) / "cgroup").read_text().splitlines()
    for line in groups:
        _, controllers, group = line.split(":", 2)
        if "memory" in controllers.split(","):
            root = root / "memory"
            limit, usage = "memory.limit_in_bytes", "memory.usage_in_bytes"
            break
    else:
        group = next((line[3:] for line in groups if line.startswith("0::")), "")
        limit, usage = "memory.max", "memory.current"
    if not group.startswith("/") or ".." in Path(group).parts:
        raise ValueError("unresolved memory cgroup")
    path = root / group.lstrip("/")
    margins = []
    while True:
        if path == root and limit == "memory.max" and not (path / limit).exists():
            break
        bound = (path / limit).read_text().strip()
        if bound != "max" and int(bound) < 1 << 60:
            margins.append((int(bound) - int((path / usage).read_text())) // (1 << 20))
        if path == root:
            break
        path = path.parent
    return min(margins, default=None)


def memory():
    fields = {}
    for line in Path("/proc/meminfo").read_text().splitlines():
        key, value = line.split(":", 1)
        if key in ("MemTotal", "MemAvailable", "MemFree"):
            fields[key] = int(value.split()[0]) // 1024
    return fields


def business_metrics(data):
    """Validate a complete business-group run independently of its exit code."""
    totals, stages, routes, threads = {}, {}, {}, {}
    for line in data.splitlines():
        row = {}
        for field in line.split():
            name, raw = field.split("=")
            if name in row:
                raise ValueError("duplicate metric " + name)
            row[name] = int(raw) if raw.isdecimal() else raw
        category = next((key for key in ("stage", "route", "thread") if key in row), None)
        if category:
            table = {"stage": stages, "route": routes, "thread": threads}[category]
            index = row.pop(category)
            if index in table:
                raise ValueError("duplicate " + category)
            table[index] = row
        elif totals.keys() & row.keys():
            raise ValueError("duplicate run totals")
        else:
            totals.update(row)
    expected = dict(accounts=4, strategies_per_account=2, contracts=4, routes=32,
                    orders_per_route=6250, orders=200000, slots=500000, generations=4,
                    rate=4000, closed_day=20241128, next_day=20241129,
                    verified_external_facts=400000, verified_settlement_lines=200000,
                    verified_accounts=4, verified_positions=16, verified_orders=200000,
                    verified_receipts=32, functional="passed", performance="passed",
                    enforce_performance=1)
    for key, value in expected.items():
        if totals.get(key) != value:
            raise ValueError("missing or incorrect " + key)
    day = 86400 * 10**9
    if not (day <= totals["arrival_ns"] <= totals["accepted_ns"] < day + 1000250000
            and totals["elapsed_ns"] >= totals["accepted_ns"] and totals["peak_accepted"] >= 4000
            and totals["replica_rows"] == totals["verified_rows"] == totals["history_rows"] + 27
            and totals["history_rows"] == 600001 and totals["replica_bytes"] > 0
            and 0 < totals["planned_bytes"] <= totals["ceiling_bytes"]
            and totals["maxrss"] > 0 and min(totals["minor"], totals["major"]) >= 0):
        raise ValueError("duration, rate, archive or memory mismatch")
    if set(routes) != set(range(32)):
        raise ValueError("missing route")
    for i, row in routes.items():
        if (row["n"], row["account"], row["strategy"], row["contract"]) != (
                6250, 10 + i % 4, i // 16, 99 + i // 4 % 4):
            raise ValueError("wrong binding")
        if min(row["BC_ns"], row["AC_ns"], row["AD_ns"]) < 0:
            raise ValueError("invalid route timing")
    if set(stages) != {"scheduled-A", "AB", "BC", "AC", "CD", "AD", "scheduled-D", "D-report"}:
        raise ValueError("missing timing stage")
    for name, row in stages.items():
        if (row["n"] != 200000 or not 0 <= row["p50_ns"] <= row["p99_ns"] <= row["p999_ns"] <= row["max_ns"]
                or row["p99_ns"] > {"BC": 10000, "AC": 50000, "AD": 100000}.get(name, row["max_ns"])):
            raise ValueError("timing mismatch " + name)
    return dict(totals=totals, stages=stages, bindings=routes, threads=threads)


def run(binary, config, summary):
    # The operator also checks the effective cgroup limits before launch.
    initial = memory()
    if initial["MemTotal"] < 16384 or initial["MemAvailable"] < 12288 or initial["MemFree"] < 5120:
        raise RuntimeError("insufficient physical memory")
    report = {"start_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
              "state": "starting", "minimum_available_mib": initial["MemAvailable"]}
    with summary.open("x") as out:
        json.dump(report, out)

    def publish():
        report["elapsed_seconds"] = int(time.monotonic() - start)
        with tempfile.NamedTemporaryFile(mode="w", dir=summary.parent, delete=False) as out:
            json.dump(report, out, sort_keys=True)
        os.replace(out.name, summary)

    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    # The mixed workload reserves over 6 GiB before replay and SDK overhead.
    business = config is None
    limit = (12 if business else 4) << 30
    resource.setrlimit(resource.RLIMIT_AS, (limit, limit))
    os.nice(10)
    with tempfile.TemporaryDirectory(dir=summary.parent) as work, tempfile.TemporaryFile() as metrics:
        command = [binary, "--soak-24h"] if business else [binary, "--daily-soak", config]
        report.update(workload="business" if business else "session", binary=str(binary))
        child, start = launch(command, work, metrics, report)
        report.update(state="running", pid=child.pid)
        last = -60
        try:
            while child.poll() is None:
                current = memory()
                available = current["MemAvailable"]
                report["minimum_available_mib"] = min(available, report["minimum_available_mib"])
                elapsed = time.monotonic() - start
                reasons = [name for name, triggered in (
                    ("low_available", available < 8192),
                    ("low_free", current["MemFree"] < 3072),
                    ("timeout", elapsed > MAX_SECONDS)) if triggered]
                if reasons or elapsed - last >= 60:
                    report.update(available_mib=available, free_mib=current["MemFree"])
                    try:
                        report["cgroup_margin_mib"] = cgroup_headroom(child.pid)
                    except (OSError, ValueError):
                        report["cgroup_margin_mib"] = "unavailable"
                    if reasons:
                        report.update(state="guard_stop", guard_reasons=reasons,
                                      guard_available_mib=available, guard_free_mib=current["MemFree"],
                                      guard_elapsed_seconds=int(elapsed))
                    # pread leaves the child writer's offset untouched.
                    data = os.pread(metrics.fileno(), 16384, 0).decode(errors="replace")
                    for line in data.split("\n")[:-1]:
                        if line.startswith("completed="):
                            report.update({k: int(v) for k, v in
                                           (field.split("=") for field in line.split())})
                    publish()
                    if reasons:
                        break
                    last = elapsed
                time.sleep(1)
        finally:
            if child.poll() is None:
                child.kill()
            report["returncode"] = child.wait()
            # A successful exit can occur between polls. Check the exact
            # duration before rounding or spending time parsing the report.
            duration = time.monotonic() - start
            report["child_elapsed_seconds"] = duration
            if report["state"] == "running" and duration > MAX_SECONDS:
                report.update(state="guard_stop", guard_reasons=["timeout"],
                              guard_elapsed_seconds=int(duration))
            report["peak_kib"] = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
            if report["state"] == "running":
                report["state"] = "failed" if child.returncode else "verifying"
            publish()
        if business:
            metrics.seek(0)
            data = metrics.read().decode(errors="replace")
            report["output"] = data
            try:
                report["business"] = business_metrics(data)
                if duration < 86400:
                    raise ValueError("supervisor observed less than 24 hours")
            except (KeyError, TypeError, ValueError) as exc:
                report["validation_error"] = str(exc)
            if report["state"] == "verifying":
                report["state"] = "failed" if "validation_error" in report else "passed"
            publish()
            return int(report["state"] != "passed")
        if report["state"] != "verifying":
            return 1
        metrics.seek(0)
        for field in metrics.read().decode().split():
            key, value = field.split("=")
            report[key] = int(value)
    if (duration < 86400 or report.get("count") != 200000 or
            report.get("completed") != 200000 or report.get("pending") != 400000 or
            report.get("reopened") != 1 or report.get("position") != 199999 or
            report.get("working") != 1):
        report["state"] = "failed"
        publish()
        return 1
    report["state"] = "passed"
    publish()
    return 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--business", action="store_true", help="group workload with built-in config")
    parser.add_argument("config", type=Path, nargs="?")
    parser.add_argument("summary", type=Path)
    args = parser.parse_args()
    if args.business != (args.config is None):
        parser.error("supply a session config or select --business without a config")
    config = None if args.business else args.config.resolve(strict=True)
    raise SystemExit(run(args.binary.resolve(strict=True), config,
                         args.summary.absolute()))
