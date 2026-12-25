#!/usr/bin/env python3
"""Check GRC2 owner and gateway trace windows under Linux strace.

Per-thread logs separate the measured operations from storage. In reports
mode, each stalled sidecar must span the corresponding business windows.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from decimal import Decimal
from pathlib import Path


EXPECTED_WINDOWS = (
    "classified_projection", "grc2_submit", "grc2_completion",
    "route_ready", "route_claim", "route_backpressure",
)
SCHEDULED_WINDOWS = ("scheduled_causal_tick",)
GROUP_WINDOWS = {
    "execution": ("host_group_execution", "fills.gtw"),
    "strategy": ("host_group_strategy", "group-peer.gqd"),
}
EPOCH_PREFIX = re.compile(r"^(\d+\.\d+)\s+")
REPORT_TIMELINE = (
    "protected_reports", "gateway_first_receive", "memory_gateway", "gateway_cancel_receive",
)
REPORT_IO = re.compile(r"^(write|fsync|fdatasync|close)\((\d+<[^>]+/((?:reports|gateway)\.msf)>)")
BUSINESS_WINDOWS = ("business_orders", "business_reports")
BUSINESS_IO = re.compile(r"^(write|fsync|fdatasync|close)\((\d+<[^>]+/((?:primary|replica)\.goa)>)")
BUSINESS_WRITE = re.compile(r', "GOA1.*"(?:\.\.\.)?, (\d+)\) = (\d+)$')
# Sidecar V1 data frame: 10 bytes of header, 23 words, 8 bytes of trailer.
FULL_WRITE = re.compile(r', "MSF1.*", 202\) = 202$')
STDERR_DESCRIPTOR = re.compile(r"^write\(2<[^>]*>, ")


class TraceViolation(RuntimeError):
    pass


def marker_line(kind, label):
    message = f"GTRADER_HOT_{kind}:{label}"
    size = len(message) + 1
    return f'write(2, "{message}\\n", {size}) = {size}'


def check_trace_files(paths, expected_windows=EXPECTED_WINDOWS, scheduled=False,
                      group_owner=None, reports=False, business=False):
    timed = reports or business or group_owner is not None
    if business:
        expected_windows = BUSINESS_WINDOWS
    storage_io = BUSINESS_IO if business else REPORT_IO
    repeating = scheduled and group_owner is None
    journal = "fills.gtw"
    if group_owner is not None:
        label, journal = GROUP_WINDOWS[group_owner]
        expected_windows = (label,)
    sync_pattern = (re.compile(rf"^(?:fsync|fdatasync)\(\d+<[^>]+/{re.escape(journal)}>\) = 0$")
                    if scheduled or group_owner is not None else None)
    if not paths:
        raise TraceViolation("missing per-thread trace files")
    windows = {"owner": expected_windows}
    if reports:
        windows = {"owner": REPORT_TIMELINE[::2], "gateway": REPORT_TIMELINE[1::2]}
    threads = {}
    completed = {role: [] for role in windows}
    intervals = {}
    sync_events = []
    storage_commits = []
    for path in paths:
        writes = {}
        role = None
        inside = None
        begun = None
        for line_number, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
            timestamp = None
            if timed:
                prefix = EPOCH_PREFIX.match(line)
                if prefix:
                    timestamp = Decimal(prefix[1])
                    line = line[prefix.end():]
            if sync_pattern and sync_pattern.fullmatch(line):
                sync_events.append((path, timestamp))
            if (reports or business) and (io := storage_io.match(line)):
                operation, descriptor, name = io.groups()
                # Only a complete data frame counts. An intervening close,
                # another write or a failed sync invalidates the prior write.
                written = writes.pop(descriptor, None)
                if operation == "write":
                    if business:
                        match = BUSINESS_WRITE.fullmatch(line, io.end())
                        # GOA1 carries 96 payload words plus 202 framing bytes.
                        if (match and match[1] == match[2] and 0 < int(match[1]) <= 64 * 970
                                and int(match[1]) % 970 == 0):
                            writes[descriptor] = timestamp
                    elif FULL_WRITE.fullmatch(line, io.end()):
                        writes[descriptor] = timestamp
                elif (operation == "fsync" and line[io.end():] == ") = 0"
                      and written is not None and timestamp is not None):
                    storage_commits.append((name, path, written, timestamp))
            if "GTRADER_HOT_" in line:
                if timed and timestamp is None:
                    raise TraceViolation(f"missing marker timestamp at {path}:{line_number}")
                line = STDERR_DESCRIPTOR.sub("write(2, ", line)
                if inside is None:
                    is_gateway = reports and any(
                        line == marker_line("BEGIN", label) for label in windows["gateway"]
                    )
                    role = "gateway" if is_gateway else "owner"
                    if threads.setdefault(role, path) != path:
                        raise TraceViolation(f"markers span {role} threads at {path}:{line_number}")
                    if threads.get("gateway") == threads.get("owner"):
                        raise TraceViolation(f"owner and gateway share a thread at {path}:{line_number}")
                    count = len(completed[role])
                    if not repeating and count >= len(windows[role]):
                        raise TraceViolation(f"unexpected extra window at {path}:{line_number}")
                    label = SCHEDULED_WINDOWS[0] if repeating else windows[role][count]
                    if line != marker_line("BEGIN", label):
                        raise TraceViolation(f"malformed or out-of-order begin at {path}:{line_number}: {line}")
                    inside = label
                    begun = timestamp
                else:
                    if line != marker_line("END", inside):
                        raise TraceViolation(f"malformed or mismatched end at {path}:{line_number}: {line}")
                    completed[role].append(inside)
                    if timed:
                        if timestamp < begun:
                            raise TraceViolation(f"{role} timestamps reversed at {path}:{line_number}")
                        intervals[inside] = (begun, timestamp)
                    inside = None
                continue
            if inside is not None and not line.startswith(("--- SIG", "+++ exited")):
                raise TraceViolation(
                    f"forbidden syscall in {role} window {inside} "
                    f"thread {path.name}:{line_number}: {line}"
                )
        if inside is not None:
            raise TraceViolation(f"unfinished {role} window in {path}")
    if repeating and len(completed["owner"]) < 2:
        raise TraceViolation("missing repeated scheduled causal owner windows")
    if not repeating:
        for role, labels in windows.items():
            if tuple(completed[role]) != labels:
                raise TraceViolation(
                    f"expected exact {role} windows {labels}, found {tuple(completed[role])}"
                )
    interval = intervals.get(expected_windows[0]) if group_owner is not None else None
    if sync_pattern and not any(
        path != threads["owner"] and (interval is None or
                                      (timestamp is not None and interval[0] <= timestamp <= interval[1]))
        for path, timestamp in sync_events
    ):
        raise TraceViolation(f"missing successful {journal} sync on a non-owner thread")
    if reports:
        for before, after in zip(REPORT_TIMELINE, REPORT_TIMELINE[1:]):
            if intervals[before][1] > intervals[after][0]:
                raise TraceViolation(f"out-of-order windows {before} and {after}")
        # One suspended gateway write covers both receives and the intervening
        # owner work. Neither measured thread may supply the storage evidence.
        for name, first, last in (
            ("reports.msf", "protected_reports", "protected_reports"),
            ("gateway.msf", "gateway_first_receive", "gateway_cancel_receive"),
        ):
            if not any(
                file == name and path not in threads.values()
                and written < intervals[first][0] and synced > intervals[last][1]
                for file, path, written, synced in storage_commits
            ):
                raise TraceViolation(f"missing non-owner {name} write and fsync spanning {first} to {last}")
    if business:
        orders, fills = (intervals[label] for label in BUSINESS_WINDOWS)
        if orders[1] > fills[0]:
            raise TraceViolation("out-of-order business windows")
        spanning = {name: set() for name in ("primary.goa", "replica.goa")}
        for name, path, written, synced in storage_commits:
            if path != threads["owner"] and written < orders[0] and synced > fills[1]:
                spanning[name].add(path)
        if not any(p != r for p in spanning["primary.goa"] for r in spanning["replica.goa"]):
            raise TraceViolation("missing independent primary and replica commits spanning business windows")
    return len(completed["owner"])


def run_trace(binary, inject, scheduled=False, hosted=False, group_owner=None, memory=False,
              reports=False, ingress=False, business=False):
    strace = shutil.which("strace")
    if not strace:
        raise TraceViolation("strace is required; no trace was run")
    if not binary.is_file():
        raise TraceViolation(f"missing fixture binary: {binary}")
    with tempfile.TemporaryDirectory(prefix="gtrader-grc2-trace-") as directory:
        prefix = Path(directory) / "trace"
        environment = dict(os.environ)
        environment["GTRADER_TRACE_HOT_PATH"] = "1"
        if inject:
            environment["GTRADER_TRACE_HOT_PATH_INJECT_IO"] = "1"
        else:
            environment.pop("GTRADER_TRACE_HOT_PATH_INJECT_IO", None)
        if group_owner is not None:
            environment["GTRADER_TRACE_HOST_GROUP_OWNER"] = group_owner
        else:
            environment.pop("GTRADER_TRACE_HOST_GROUP_OWNER", None)
        scheduled = scheduled or hosted or group_owner is not None
        command = [
            strace, "-ff", "-qq", "-s", "256", "-o", str(prefix),
            "-e", "trace=all" if reports or business else
            "trace=%file,%desc,futex,%network,%memory" if memory else
            "trace=%file,%desc,futex" if scheduled or ingress else "trace=%file,%desc",
            str(binary),
        ]
        if reports or business or scheduled:
            command.insert(1, "-yy")
        if scheduled:
            if group_owner is not None:
                command.append("owner-loop-group")
            else:
                command.append("owner-loop-hosted" if hosted else "owner-loop")
        if reports or business or group_owner is not None:
            command.insert(1, "-ttt")
        result = subprocess.run(command, env=environment, capture_output=True,
                                text=True, timeout=60)
        if result.returncode:
            raise TraceViolation(
                f"fixture/strace exited {result.returncode}: {result.stderr[-1000:]}"
            )
        owner = ("ingress_denied",) if ingress else ("memory_execution",) if memory else EXPECTED_WINDOWS
        return check_trace_files(sorted(prefix.parent.glob("trace.*")),
                                 expected_windows=owner,
                                 scheduled=scheduled, group_owner=group_owner, reports=reports,
                                 business=business)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--inject", action="store_true")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--memory", action="store_true")
    mode.add_argument("--reports", action="store_true")
    mode.add_argument("--business", action="store_true")
    mode.add_argument("--ingress", action="store_true")
    mode.add_argument("--scheduled", action="store_true")
    mode.add_argument("--hosted", action="store_true")
    mode.add_argument("--group-owner", choices=GROUP_WINDOWS)
    args = parser.parse_args()
    try:
        windows = run_trace(args.binary, args.inject, args.scheduled, args.hosted,
                            args.group_owner, args.memory, args.reports, args.ingress, args.business)
    except (TraceViolation, subprocess.TimeoutExpired) as error:
        print(f"GRC2 hot-path trace failed: {error}", file=sys.stderr)
        return 1
    if args.business:
        print(f"Business trace passed with {windows} syscall-free windows during two pending archive syncs")
    elif args.ingress:
        print(f"Ingress hot-path trace passed: {windows} owner window, zero traced file, descriptor or futex calls")
    elif args.reports:
        print(f"GRC2 hot-path trace passed: {windows} owner windows and 2 gateway windows, "
              "zero traced syscalls inside these windows")
    else:
        print(f"GRC2 hot-path trace passed: {windows} owner windows, zero traced storage syscalls")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
