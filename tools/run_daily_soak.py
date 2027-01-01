#!/usr/bin/env python3
"""Run the Linux 24-hour offline test with bounded memory and a single summary."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import subprocess
import tempfile
import time


MAX_SECONDS = 87120
CHECKPOINT = re.compile(r"completed=([0-9]{1,20}) pending=([0-9]{1,20})")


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


def check_bc_rank(n, slow, basis_points, value):
    """Match the producer's zero-based sorted[n * p / 10000] against the slow suffix."""
    if (value > 10000) != (n * basis_points // 10000 >= n - slow):
        raise ValueError("BC rank disagrees with slow count")


def check_business_diagnostics(totals, crossings, splits, routes, bc):
    """Reconcile optional BC diagnostics emitted after the measured window."""
    edges = ("business_core_first_1us", "business_core_last_1us")
    fine = any(key in totals for key in edges)
    if crossings is None:
        if splits or fine:
            raise ValueError("missing crossing summary")
        return

    def counts(values, population_sum=totals["orders"]):
        slow, samples = [], 0
        for value in values:
            if not isinstance(value, str) or not re.fullmatch(r"[0-9]+/[0-9]+", value):
                raise ValueError("invalid BC counters")
            missed, population = map(int, value.split("/"))
            if missed > population:
                raise ValueError("BC misses exceed population")
            samples += population
            slow.append(missed)
        if samples != population_sum:
            raise ValueError("wrong BC population")
        return slow

    if set(crossings) != {"neither", "quote", "submit", "both"}:
        raise ValueError("wrong crossing categories")
    parts = ("quote_only", "submit_only", "both", "combined")
    expected = [totals["bc_" + name] for name in parts]
    phase = totals["business_core_over_10us_by_phase_50us"]
    if not isinstance(phase, str):
        raise ValueError("invalid phase summary")
    bins = counts(phase.split(","))
    if len(bins) != 20 or sum(counts(crossings.values())) != sum(bins) or sum(bins) != sum(expected):
        raise ValueError("BC slow totals disagree")
    if fine:
        for key, index in zip(edges, (0, 19)):
            raw = totals.get(key)
            if not isinstance(raw, str) or len(raw.split(",")) != 50:
                raise ValueError("missing or malformed BC start bins")
            population = int(phase.split(",")[index].split("/")[1])
            if sum(counts(raw.split(","), population)) != bins[index]:
                raise ValueError("fine BC misses disagree with 50 us summary")
    for key, rank in (("p50_ns", 5000), ("p99_ns", 9900), ("p999_ns", 9990), ("p9999_ns", 9999)):
        if key in bc:
            check_bc_rank(totals["orders"], sum(bins), rank, bc[key])
    if (totals["bc_worst_quote_ns"] + totals["bc_worst_submit_ns"] != bc["max_ns"]
            or not 0 <= totals["bc_worst_index"] < totals["orders"]):
        raise ValueError("BC worst sample mismatch")
    if not splits:
        return  # The original crossing format has no per-route breakdown.
    if set(splits) != set(routes) or set(splits) != set(range(totals["routes"])):
        raise ValueError("missing controller split")
    names = set(parts) | {"due_A_p99_ns", "AB_p99_ns", "quote_p99_ns", "submit_p99_ns",
                          "slow_bc", "late_input", "queued", "phase_50us"}
    tail_keys = {"BC_p999_ns", "BC_p9999_ns", "BC_max_ns", "BC_index", "BC_quote_ns", "BC_submit_ns"}
    observed = [0] * 20
    for index, row in splits.items():
        if set(row) != names or any(not isinstance(row[k], int) for k in names - {"phase_50us"}):
            raise ValueError("invalid controller split")
        raw = row["phase_50us"]
        if not isinstance(raw, str) or not re.fullmatch(r"[0-9]+(,[0-9]+){19}", raw):
            raise ValueError("invalid controller phase counts")
        phases = list(map(int, raw.split(",")))
        slow = row["slow_bc"]
        if (not max(row["late_input"], row["queued"]) <= slow <= totals["orders_per_route"]
                or sum(phases) != slow or sum(row[k] for k in parts) != slow):
            raise ValueError("controller slow counts disagree")
        route = routes[index]
        check_bc_rank(route["n"], slow, 9900, route["BC_ns"])
        # Each half exceeding the budget necessarily belongs to the slow BC suffix.
        # Do not sum the two percentiles, which can come from different samples.
        for part in ("quote", "submit"):
            rank = row[part + "_p99_ns"]
            check_bc_rank(route["n"], row[part + "_only"] + row["both"], 9900, rank)
            if rank > route["BC_ns"]:
                raise ValueError("component P99 exceeds BC P99")
        if not tail_keys.issubset(route):
            raise ValueError("missing BC route tail")
        check_bc_rank(route["n"], slow, 9990, route["BC_p999_ns"])
        check_bc_rank(route["n"], slow, 9999, route["BC_p9999_ns"])
        # With 6250 samples, the P99.99 rank is the last element.
        if (not route["BC_ns"] <= route["BC_p999_ns"] <= route["BC_p9999_ns"] == route["BC_max_ns"]
                or route["BC_max_ns"] != route["BC_quote_ns"] + route["BC_submit_ns"]
                or not 0 <= route["BC_index"] < totals["orders"]
                or route["BC_index"] % totals["routes"] != index):
            raise ValueError("BC route peak mismatch")
        if route["BC_max_ns"] > 10000:
            category = int(route["BC_quote_ns"] > 10000) + 2 * int(route["BC_submit_ns"] > 10000)
            if not row[("combined", "quote_only", "submit_only", "both")[category]]:
                raise ValueError("BC peak absent from component counts")
        observed = [a + b for a, b in zip(observed, phases)]
    # The producer scans in order and replaces a peak only on strict increase.
    peak = max(routes.values(), key=lambda r: (r["BC_max_ns"], -r["BC_index"]))
    if (peak["BC_max_ns"] != bc["max_ns"] or peak["BC_index"] != totals["bc_worst_index"]
            or peak["BC_quote_ns"] != totals["bc_worst_quote_ns"]
            or peak["BC_submit_ns"] != totals["bc_worst_submit_ns"]):
        raise ValueError("BC route peak disagrees with stage sample")
    if observed != bins or [sum(r[k] for r in splits.values()) for k in parts] != expected:
        raise ValueError("controller splits disagree with aggregate")


def business_metrics(data):
    """Validate a complete business-group run independently of its exit code."""
    totals, stages, routes, threads = {}, {}, {}, {}
    crossings, splits = None, {}
    for line in data.splitlines():
        fields = line.split()
        crossing = fields[:1] == ["business_core_over_10us_by_ms_crossing"]
        row = {}
        for field in fields[1:] if crossing else fields:
            name, raw = field.split("=")
            if name in row:
                raise ValueError("duplicate metric " + name)
            row[name] = int(raw) if raw.isdecimal() else raw
        if crossing:
            if crossings is not None:
                raise ValueError("duplicate crossing summary")
            crossings = row
            continue
        category = next((key for key in ("stage", "route", "thread", "controller_split") if key in row), None)
        if category:
            table = {"stage": stages, "route": routes, "thread": threads,
                     "controller_split": splits}[category]
            index = row.pop(category)
            if index in table:
                raise ValueError("duplicate " + category)
            table[index] = row
        elif totals.keys() & row.keys():
            raise ValueError("duplicate run totals")
        else:
            totals.update(row)
    expected = dict(accounts=4, strategies_per_account=2, contracts=4, routes=32,
                    orders_per_route=6250, orders=200000, slots=500000, generations=4, depth=32,
                    rate=4000, closed_day=20241128, next_day=20241129,
                    verified_external_facts=400000, verified_settlement_lines=200000,
                    verified_accounts=4, verified_positions=16, verified_orders=200000,
                    verified_receipts=32, functional="passed", performance="passed",
                    enforce_performance=1)
    for key, value in expected.items():
        if totals.get(key) != value:
            raise ValueError("missing or incorrect " + key)
    check_business_diagnostics(totals, crossings, splits, routes, stages["BC"])
    day = 86400 * 10**9
    if not (day <= totals["arrival_ns"] <= totals["accepted_ns"] < day + 1000250000
            and totals["drain_ns"] == totals["accepted_ns"] - totals["arrival_ns"]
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
    # Both are computed from the same arrival-to-acceptance samples.
    for key in ("p50_ns", "p99_ns", "max_ns", "over_1ms"):
        if totals[key] != stages["AD"][key]:
            raise ValueError("AD disagrees with total " + key)
    result = dict(totals=totals, stages=stages, bindings=routes, threads=threads)
    if crossings is not None:
        result["crossings"] = crossings
    if splits:
        result["controller_splits"] = splits
    return result


def capture_progress(metrics, report):
    # pread does not move the child's writer offset. Keep only complete
    # records and never copy arbitrary child fields into supervisor state.
    data = os.pread(metrics.fileno(), 16384, 0).decode(errors="replace")
    for line in data.split("\n")[:-1]:
        checkpoint = CHECKPOINT.fullmatch(line)
        if checkpoint:
            report.update(completed=int(checkpoint[1]), pending=int(checkpoint[2]))
        elif report["workload"] == "mixed32" and line.startswith(("route=", "receive=")):
            report["last_rejection"] = {
                key: int(value) for key, value in re.findall(
                    r"\b(route|receive|index|age_ns|wait_ns)=([0-9]{1,20})\b", line)}


def mixed_metrics(data):
    """Verify mixed execution, cold reconciliation and asynchronous closeout."""
    if not data.endswith("\n"):
        raise ValueError("incomplete mixed output")
    checkpoints, totals = [], {}
    for line in data.splitlines():
        checkpoint = CHECKPOINT.fullmatch(line)
        if checkpoint:
            completed, pending = map(int, checkpoint.groups())
            if completed != (len(checkpoints) + 1) * 5000 or "workload_ns" in totals:
                raise ValueError("invalid mixed checkpoint")
            checkpoints.append(dict(completed=completed, pending=pending))
            continue
        for field in line.split():
            name, raw = field.split("=")
            if name in totals or name in ("completed", "functional_only", "route", "receive"):
                raise ValueError("duplicate or disallowed mixed metric " + name)
            values = [int(value) for value in raw.split(",")]
            if min(values) < 0:
                raise ValueError("negative mixed metric " + name)
            totals[name] = values[0] if len(values) == 1 else values
    if len(checkpoints) != 40:
        raise ValueError("incomplete mixed checkpoints")
    expected = dict(full_day=1, slots=500000, depth=32, orders=200000, expansions=0, failure=0,
                    facts=700000, count=700000, pending=700000, reserved=150000, position=250000,
                    peak_cancel=150000, online_release=0, reconciled=200000, remaining=300000,
                    cold_reserved=0, confirmed_residual=150000, stored=700000, post_close_pending=0,
                    reopened_facts=700000, duplicate_claim_rejected=1)
    for name, value in expected.items():
        if totals.get(name) != value:
            raise ValueError("missing or incorrect " + name)
    # Reports are applied in pairs, in order. Only the oldest open order
    # can have a partial fill, and the first submit always reserves two lots.
    high, peak = totals["high"], totals["peak_open"]
    if not (1 <= high <= totals["depth"] and max(2, 2 * high - 1) <= peak <= 2 * high and
            totals["reserved"] <= totals["peak_reserved"] <= totals["peak_cancel"] + peak):
        raise ValueError("mixed outstanding risk mismatch")

    # Each checkpoint closes a multiple of four orders before applying the
    # next report. At most high-1 orders remain. An offer requires all prior
    # reports applied. Until its paired cancel is issued the hidden submit
    # keeps the gateway queue nonempty, blocking new reports.
    extras = {6 * (n // 4) + (0, 1, 2, 4)[n % 4] for n in range(high)}
    for row in checkpoints:
        closed = row["completed"] // 4 * 14
        if row["pending"] > totals["facts"] or row["pending"] - closed not in extras:
            raise ValueError("mixed pending facts mismatch")

    # The last 5,000 offers in soak_offset are 863.75 ms apart. A new
    # quote older than 50 ms cannot be routed. Thus all offers have been
    # published by the cutoff, and at most one window can still be open.
    orders = totals["orders"]
    reports, drain = totals["report_in_window"], totals["drain_ns"]
    p50 = totals["total_p50"]
    p99, p999, maximum, slow = totals["total"]
    if not (totals["source_in_window"] == orders
            and orders - high <= reports <= totals["venue_in_window"] <= orders
            and 86400 * 10**9 + drain <= totals["workload_ns"] <= MAX_SECONDS * 10**9
            and p50 <= p99 <= p999 <= maximum <= totals["workload_ns"] and slow <= orders):
        raise ValueError("mixed timing mismatch")

    # Final reports are applied in order. The first outside the window
    # waits at least until the cutoff. The last waits through the drain.
    # Exactly on the boundary counts as outside with zero drain.
    outside = orders - reports
    interval = (4320 * 10**9 - 5000 * 250_000) // 5000
    # Report j precedes routing j+high, whose quote expires in 50 ms.
    # The final high orders instead finish by cutoff + drain.
    if maximum > high * interval + max(50_000_000, drain):
        raise ValueError("mixed report exceeds outstanding window")
    if outside:
        if maximum < max(outside * interval, interval + drain):
            raise ValueError("inconsistent mixed report tail")
    elif drain:
        raise ValueError("drain without an outstanding report")

    # pipeline_day pauses every 1,000th order except the last. In each
    # burst, 3/6 ms stalls at 250 us spacing force 9/21 reports >= 1 ms.
    # Stall 5 also delays the first sparse order. Stalls 6-10 affect one
    # each. None overlap the final outstanding window.
    forced = orders // 10000 * (9 + 21 + 9 + 21 + 2 + 5) - 1
    # 99 six-ms stalls plus three successors to each of the 40 burst
    # six-ms stalls give at least 219 reports >= 5.25 ms (rank 200).
    if slow < forced + outside or p999 < 5_250_000 or maximum < 6_000_000:
        raise ValueError("mixed report omits mandatory pauses")

    # show() uses zero-based sorted ranks and counts every value >= 1 ms.
    ranks = ((p50, orders // 2), (p99, orders * 99 // 100))
    for value, rank in ranks:
        if (value >= 1000000) != (slow >= orders - rank):
            raise ValueError("mixed latency rank disagrees with slow count")
    return dict(checkpoints=checkpoints, totals=totals)


def run(binary, config, summary, mixed32=False):
    business = config is None
    if mixed32 and business:
        raise ValueError("mixed32 requires a session config")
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
    # Only the business group uses the larger address-space budget.
    # The mixed32 preview and the full session both use 4 GiB.
    limit = (12 if business else 4) << 30
    resource.setrlimit(resource.RLIMIT_AS, (limit, limit))
    os.nice(10)
    with tempfile.TemporaryDirectory(dir=summary.parent) as work, tempfile.TemporaryFile() as metrics:
        mode = "--daily-mixed32-soak" if mixed32 else "--daily-soak"
        command = [binary, "--soak-24h"] if business else [binary, mode, config]
        workload = "business" if business else "mixed32" if mixed32 else "session"
        report.update(workload=workload, binary=str(binary))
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
                    capture_progress(metrics, report)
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
            capture_progress(metrics, report)
            report["peak_kib"] = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
            if report["state"] == "running":
                report["state"] = "failed" if child.returncode else "verifying"
            publish()
        if business or mixed32:
            metrics.seek(0)
            data = metrics.read().decode(errors="replace")
            report["output"] = data
            try:
                report[workload] = business_metrics(data) if business else mixed_metrics(data)
                if duration < 86400:
                    raise ValueError("supervisor observed less than 24 hours")
                if business:
                    totals = report[workload]["totals"]
                    # Archiving and reopening follow the timed workload. Both
                    # measurements are truncated to whole milliseconds.
                    tail_ms = totals["seal_ms"] + totals["replay_and_reseal_ms"]
                    if totals["elapsed_ns"] + tail_ms * 10**6 > duration * 10**9:
                        raise ValueError("business phases exceed observed process lifetime")
                    requested = int(os.environ.get("GTRADER_SOAK_OWNER_LEAD_MS", "1"))
                    # Archived default runs predate the explicit lead metric.
                    if not 1 <= requested <= 50 or totals.get("owner_lead_ms", 1) != requested:
                        raise ValueError("business owner wake-up mismatch")
                    if requested > 1 and not (
                            totals["placement"] == totals["dedicated_feed"] == 1
                            and totals["owner_cpu"] != totals["publisher_cpu"]
                            and min(totals["owner_cpu"], totals["publisher_cpu"]) >= 0
                            and 1 <= totals["worker_cpus"] <= totals["allowed_cpus"] - 2):
                        raise ValueError("business owner placement mismatch")
                if mixed32:
                    # Each measured phase completes before the next begins.
                    phases = ("setup_ns", "workload_ns", "cold_ns", "catchup_ns", "reopen_ns")
                    if sum(report[workload]["totals"][key] for key in phases) > duration * 10**9:
                        raise ValueError("mixed phases exceed observed process lifetime")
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
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--business", action="store_true", help="group workload with built-in config")
    mode.add_argument("--mixed32", action="store_true", help="mixed orders and sidecar closeout with session config")
    parser.add_argument("config", type=Path, nargs="?")
    parser.add_argument("summary", type=Path)
    args = parser.parse_args()
    if args.business != (args.config is None):
        parser.error("supply a session config or select --business without a config")
    config = None if args.business else args.config.resolve(strict=True)
    raise SystemExit(run(args.binary.resolve(strict=True), config,
                         args.summary.absolute(), args.mixed32))
