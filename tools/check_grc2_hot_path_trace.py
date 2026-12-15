#!/usr/bin/env python3
"""Check GRC2 owner-thread trace windows under Linux strace.

The fixture writes test-only stderr markers. A separate trace file per thread
keeps the background journal worker's legitimate storage calls out of the
business owner's windows.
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
REPORT_IO = re.compile(r"^(write|fsync|fdatasync)\((\d+<[^>]+/reports\.msf>)")
STDERR_DESCRIPTOR = re.compile(r"^write\(2<[^>]*>, ")


class TraceViolation(RuntimeError):
    pass


def marker_line(kind, label):
    message = f"GTRADER_HOT_{kind}:{label}"
    size = len(message) + 1
    return f'write(2, "{message}\\n", {size}) = {size}'


def check_trace_files(paths, expected_windows=EXPECTED_WINDOWS, scheduled=False,
                      group_owner=None, reports=False):
    timed = reports or group_owner is not None
    if reports:
        expected_windows = ("protected_reports",)
    repeating = scheduled and group_owner is None
    journal = "fills.gtw"
    if group_owner is not None:
        label, journal = GROUP_WINDOWS[group_owner]
        expected_windows = (label,)
    sync_pattern = (re.compile(rf"^(?:fsync|fdatasync)\(\d+<[^>]+/{re.escape(journal)}>\) = 0$")
                    if scheduled or group_owner is not None else None)
    if not paths:
        raise TraceViolation("missing per-thread trace files")
    completed = []
    owner_path = None
    sync_events = []
    report_commits = []
    interval = None
    for path in paths:
        writes = {}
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
            if reports and (io := REPORT_IO.match(line)):
                operation, descriptor = io.groups()
                if operation == "write":
                    if re.search(r"\) = [1-9]\d*$", line):
                        writes[descriptor] = timestamp
                else:
                    written = writes.pop(descriptor, None)
                    if written is not None and timestamp is not None and line.endswith(") = 0"):
                        report_commits.append((path, written, timestamp))
            if "GTRADER_HOT_" in line:
                if timed and timestamp is None:
                    raise TraceViolation(f"missing owner timestamp at {path}:{line_number}")
                line = STDERR_DESCRIPTOR.sub("write(2, ", line)
                if owner_path is None:
                    owner_path = path
                elif owner_path != path:
                    raise TraceViolation(
                        f"markers span owner threads {owner_path.name} and {path.name}"
                    )
                if inside is None:
                    if not repeating and len(completed) >= len(expected_windows):
                        raise TraceViolation(f"unexpected extra window at {path}:{line_number}")
                    label = SCHEDULED_WINDOWS[0] if repeating else expected_windows[len(completed)]
                    if line != marker_line("BEGIN", label):
                        raise TraceViolation(f"malformed or out-of-order begin at {path}:{line_number}: {line}")
                    inside = label
                    begun = timestamp
                else:
                    if line != marker_line("END", inside):
                        raise TraceViolation(f"malformed or mismatched end at {path}:{line_number}: {line}")
                    completed.append(inside)
                    if timed:
                        if timestamp < begun:
                            raise TraceViolation(f"owner timestamps reversed at {path}:{line_number}")
                        interval = (begun, timestamp)
                    inside = None
                continue
            if inside is not None and not line.startswith(("--- SIG", "+++ exited")):
                raise TraceViolation(
                    f"forbidden syscall in owner window {inside} "
                    f"thread {path.name}:{line_number}: {line}"
                )
        if inside is not None:
            raise TraceViolation(f"unfinished owner window in {path}")
    if repeating and len(completed) < 2:
        raise TraceViolation("missing repeated scheduled causal owner windows")
    if not repeating and len(completed) != len(expected_windows):
        raise TraceViolation(
            f"expected exact windows {expected_windows}, found {tuple(completed)}"
        )
    if sync_pattern and not any(
        path != owner_path and (interval is None or
                                (timestamp is not None and interval[0] <= timestamp <= interval[1]))
        for path, timestamp in sync_events
    ):
        raise TraceViolation(f"missing successful {journal} sync on a non-owner thread")
    # The first data write precedes the owner window. The matching fsync
    # must still be outstanding until after the protected work finishes.
    if reports and not any(
        path != owner_path and written <= interval[0] and synced >= interval[1]
        for path, written, synced in report_commits
    ):
        raise TraceViolation("missing non-owner reports.msf write and sync spanning the owner window")
    return len(completed)


def run_trace(binary, inject, scheduled=False, hosted=False, group_owner=None, memory=False,
              reports=False):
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
            "-e", "trace=all" if reports else
            "trace=%file,%desc,futex,%network,%memory" if memory else
            "trace=%file,%desc,futex" if scheduled else "trace=%file,%desc",
            str(binary),
        ]
        if memory:
            command.append("owner-loop-memory-sidecar")
        if reports or scheduled:
            command.insert(1, "-yy")
        if scheduled:
            if group_owner is not None:
                command.append("owner-loop-group")
            else:
                command.append("owner-loop-hosted" if hosted else "owner-loop")
        if reports or group_owner is not None:
            command.insert(1, "-ttt")
        result = subprocess.run(command, env=environment, capture_output=True,
                                text=True, timeout=60)
        if result.returncode:
            raise TraceViolation(
                f"fixture/strace exited {result.returncode}: {result.stderr[-1000:]}"
            )
        return check_trace_files(sorted(prefix.parent.glob("trace.*")),
                                 expected_windows=("memory_execution",) if memory else EXPECTED_WINDOWS,
                                 scheduled=scheduled, group_owner=group_owner, reports=reports)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--inject", action="store_true")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--memory", action="store_true")
    mode.add_argument("--reports", action="store_true")
    mode.add_argument("--scheduled", action="store_true")
    mode.add_argument("--hosted", action="store_true")
    mode.add_argument("--group-owner", choices=GROUP_WINDOWS)
    args = parser.parse_args()
    try:
        windows = run_trace(args.binary, args.inject, args.scheduled, args.hosted,
                            args.group_owner, args.memory, args.reports)
    except (TraceViolation, subprocess.TimeoutExpired) as error:
        print(f"GRC2 hot-path trace failed: {error}", file=sys.stderr)
        return 1
    print(f"GRC2 hot-path trace passed: {windows} owner windows, zero traced storage syscalls")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
