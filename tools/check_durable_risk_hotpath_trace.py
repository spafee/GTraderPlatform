#!/usr/bin/env python3
"""Trace file and descriptor syscalls inside named durable Risk owner windows."""

import argparse
from decimal import Decimal
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


class TraceViolation(RuntimeError):
    pass


MARKER = re.compile(
    r'^write\(2(?:<[^>]*>)?, "GTRADER_RISK_(BEGIN|END):([a-z0-9_]+)\\n", (\d+)\)\s+=\s+(\d+)$'
)
TIMED_SYSCALL = re.compile(r"^(\d+\.\d+)\s+(.*?)\s+<(\d+\.\d+)>$")
JOURNAL_SYSCALL = re.compile(
    r"^(write|pwrite64|fsync|fdatasync)\(\d+<([^>]+)>.*\)\s+=\s+(\d+)$"
)


def timed_syscall(line: str) -> tuple[int, str, int] | None:
    match = TIMED_SYSCALL.fullmatch(line)
    if match is None:
        return None
    return (int(Decimal(match[1]) * 1_000_000_000), match[2],
            int(Decimal(match[3]) * 1_000_000_000))


EXPECTED_WINDOWS = {
    "gtrader_risk_cancel_liability_test": {"ledger_api", "cancel_register", "cancel_transfer"},
    "gtrader_durable_risk_correction_test": {"correction_api"},
    "gtrader_preallocated_risk_oms_v1_test": {"correction_owner"},
    "gtrader_grc2_commit_gate_v1_test": {
        "correction_query", "correction_query_unbound"},
    "gtrader_causal_recovery_v1_test": {"verified_correction_query"},
    "gtrader_cancel_owner_credential_v1_test": {"live_cancel_submit", "live_cancel_apply"},
    "gtrader_grc2_route_outbox_v1_test": {
        "live_correction_submit", "live_correction_complete", "live_correction_query"},
    "gtrader_current_retirement_view_test": {"baseline_v1_factory"},
    "gtrader_cumulative_baseline_format_v2_test": {"baseline_v2_factory"},
}

def inspect(paths: list[Path], expected_windows: set[str],
            timed: bool = False) -> tuple[Path, tuple[Path, str] | None]:
    windows = {}
    violations = []
    for path in paths:
        active = None
        for number, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
            if timed and (entry := timed_syscall(line)):
                line = entry[1]
            if "GTRADER_RISK_" in line:
                match = MARKER.fullmatch(line)
                if not match:
                    raise TraceViolation(f"malformed marker {path}:{number}: {line}")
                kind, label, length, returned = match.groups()
                expected = len(f"GTRADER_RISK_{kind}:{label}\n")
                if int(length) != expected or int(returned) != expected:
                    raise TraceViolation(f"malformed marker length {path}:{number}")
                if kind == "BEGIN":
                    if active is not None or label in windows:
                        raise TraceViolation(f"nested or duplicate owner window {label} in {path}:{number}")
                    windows[label] = path
                    active = label
                else:
                    if active != label:
                        raise TraceViolation(f"unmatched owner end {label} in {path}:{number}")
                    active = None
                continue
            if active:
                violations.append((path, line))
        if active:
            raise TraceViolation(f"unfinished owner window in {path}")
    if not windows:
        raise TraceViolation("no owner windows found")
    if len(set(windows.values())) != 1:
        raise TraceViolation("owner window spans multiple TIDs")
    if set(windows) != expected_windows:
        raise TraceViolation(f"owner windows differ: expected {sorted(expected_windows)}, found {sorted(windows)}")
    if violations:
        return next(iter(windows.values())), violations[0]
    return next(iter(windows.values())), None


def is_injected_open(line: str) -> bool:
    return re.match(r'^open(?:at|at2)?\(.*"/dev/null"', line) is not None


def require_worker_journal_io(paths: list[Path], owner_tid: Path,
                              journals: str | tuple[str, ...],
                              require_write: bool = False, timed: bool = False) -> None:
    names = (journals,) if isinstance(journals, str) else journals

    def journal_covered(log: str, journal: str) -> bool:
        descriptor = r"\d+<[^>]+/" + re.escape(journal) + r">"
        sync = re.compile(r"^(?:fsync|fdatasync)\(" + descriptor + r"\)\s+=\s+0$", re.M)
        if not require_write:
            return sync.search(log) is not None
        write = re.search(r"^(?:write|pwrite64)\(" + descriptor +
                          r",.*\)\s+=\s+[1-9]\d*$", log, re.M)
        return write is not None and sync.search(log, write.end()) is not None

    for path in paths:
        if path == owner_tid:
            continue
        log = path.read_text(errors="replace")
        if timed:
            log = "\n".join(entry[1] for line in log.splitlines()
                            if (entry := timed_syscall(line)))
        if all(journal_covered(log, journal) for journal in names):
            return
    operation = "write and sync" if require_write else "sync"
    raise TraceViolation(f"no successful {', '.join(names)} {operation} on one non-owner TID")


def measure_worker_journal_syscalls(paths: list[Path], owner: Path, window: str,
                                    journals: tuple[str, ...]) -> dict[str, dict[str, int]]:
    bounds = {}
    for line in owner.read_text(errors="replace").splitlines():
        if (entry := timed_syscall(line)) and (marker := MARKER.fullmatch(entry[1])):
            if marker[2] == window:
                bounds[marker[1]] = entry[0] + (entry[2] if marker[1] == "BEGIN" else 0)
    if "BEGIN" not in bounds or "END" not in bounds or bounds["BEGIN"] >= bounds["END"]:
        raise TraceViolation(f"missing or invalid timing bounds for {window}")
    metrics = {name: dict(write_calls=0, write_ns=0, sync_calls=0, sync_ns=0)
               for name in journals}
    for path in paths:
        if path == owner:
            continue
        for line in path.read_text(errors="replace").splitlines():
            entry = timed_syscall(line)
            if not entry or entry[0] < bounds["BEGIN"] or entry[0] + entry[2] > bounds["END"]:
                continue
            match = JOURNAL_SYSCALL.fullmatch(entry[1])
            if not match or (name := Path(match[2]).name) not in metrics:
                continue
            sync = match[1] in {"fsync", "fdatasync"}
            result = int(match[3])
            if (sync and result == 0) or (not sync and result > 0):
                kind = "sync" if sync else "write"
                metrics[name][kind + "_calls"] += 1
                metrics[name][kind + "_ns"] += entry[2]
    for name, values in metrics.items():
        if not values["write_calls"] or not values["sync_calls"]:
            raise TraceViolation(f"no successful write and sync for {name} inside {window}")
    return metrics


def run(binary: Path, inject: bool, fixture_args: list[str], timed: bool = False) -> int:
    executable = shutil.which("strace")
    if executable is None:
        raise TraceViolation("strace is required; no trace was run")
    if not binary.is_file():
        raise TraceViolation(f"missing fixture binary: {binary}")
    with tempfile.TemporaryDirectory(prefix="gtrader-durable-risk-trace-") as directory:
        prefix = Path(directory) / "trace"
        environment = dict(os.environ)
        environment["GTRADER_TRACE_DURABLE_RISK"] = "1"
        environment.pop("GTRADER_MEASURE_RISK_OWNER_LATENCY", None)
        if inject:
            environment["GTRADER_TRACE_INJECT_RISK_IO"] = "1"
        else:
            environment.pop("GTRADER_TRACE_INJECT_RISK_IO", None)
        expected_windows = EXPECTED_WINDOWS.get(binary.name)
        if expected_windows is None:
            raise TraceViolation(f"unknown fixture binary: {binary.name}")
        live_fill = (binary.name == "gtrader_grc2_route_outbox_v1_test" and
                     fixture_args[:1] == ["owner-loop-durable-fill"])
        if live_fill:
            expected_windows = {"live_fill_owner", "live_fill_query"}
        fixture_args = [str(binary), *fixture_args]
        if binary.name in {
            "gtrader_current_retirement_view_test",
            "gtrader_cumulative_baseline_format_v2_test",
        }:
            fixture_args.append("--trace-owner-window")
        trace_filter = "trace=%file,%desc"
        journals = {
            "gtrader_causal_recovery_v1_test": ("correction.gtc",),
            "gtrader_cancel_owner_credential_v1_test": ("cancel.grk", "cancel.omj"),
            "gtrader_grc2_route_outbox_v1_test": ("group.gtc",),
        }.get(binary.name, ())
        if live_fill:
            journals = ("live-fill.grk", "live-fill.omj")
        timed_windows = {
            "gtrader_cancel_owner_credential_v1_test":
                ("live_cancel_submit", ("cancel.grk", "cancel.omj")),
            "gtrader_grc2_route_outbox_v1_test":
                ("live_correction_complete", ("group.gtc", "group.grk", "group.omj")),
        }
        timing = (("live_fill_owner", journals) if live_fill
                  else timed_windows.get(binary.name))
        if timed and (inject or timing is None):
            raise TraceViolation("timing requires the positive live fill, cancel or correction fixture")
        trace_options = []
        if journals:
            trace_filter += ",futex,clock_nanosleep,nanosleep,sched_yield,wait4,waitid"
            trace_options.append("-y")
        if timed:
            trace_options.extend(("-ttt", "-T"))
        result = subprocess.run(
            [executable, "-ff", "-qq", "-s", "256", "-o", str(prefix),
             "-e", trace_filter, *trace_options, *fixture_args],
            env=environment, capture_output=True, text=True, timeout=60,
            check=False,
        )
        if result.returncode:
            raise TraceViolation(f"fixture/strace exit {result.returncode}: "
                                 f"{result.stderr[-1000:]}")
        paths = sorted(prefix.parent.glob("trace.*"))
        owner_tid, violation = inspect(paths, expected_windows, timed)
        if journals:
            require_worker_journal_io(paths, owner_tid, journals,
                                      require_write=binary.name != "gtrader_causal_recovery_v1_test",
                                      timed=timed)
        if inject:
            if not violation or not is_injected_open(violation[1]):
                raise TraceViolation("injected open was not detected in owner window")
            print(f"negative control detected on TID {violation[0].name.rsplit('.', 1)[-1]}: "
                  f"{violation[1]}")
            return 1
        if violation:
            raise TraceViolation(
                f"forbidden syscall in durable Risk owner window TID "
                f"{violation[0].name.rsplit('.', 1)[-1]}: {violation[1]}"
            )
        print(f"durable Risk owner window passed on TID "
              f"{owner_tid.name.rsplit('.', 1)[-1]}")
        if timed:
            window, names = timing
            print("durable_risk_worker_syscall_latency " + json.dumps({
                "window": window,
                "journals": measure_worker_journal_syscalls(paths, owner_tid, window, names),
            }, sort_keys=True))
        return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--inject", action="store_true")
    parser.add_argument("--measure-worker-journals", action="store_true")
    parser.add_argument("--fixture-arg", action="append", default=[])
    args = parser.parse_args()
    try:
        return run(args.binary, args.inject, args.fixture_arg, args.measure_worker_journals)
    except (TraceViolation, subprocess.TimeoutExpired) as error:
        print(f"Durable Risk trace failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
