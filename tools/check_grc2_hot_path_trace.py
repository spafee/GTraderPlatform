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
from pathlib import Path


EXPECTED_WINDOWS = (
    "classified_projection", "grc2_submit", "grc2_completion",
    "route_ready", "route_claim", "route_backpressure",
)
SCHEDULED_WINDOWS = ("scheduled_causal_tick",)
INGRESS_WAL_SYNC = re.compile(r"^(?:fsync|fdatasync)\(\d+<[^>]+/fills\.gtw>\) = 0$")
STDERR_DESCRIPTOR = re.compile(r"^write\(2<[^>]*>, ")


class TraceViolation(RuntimeError):
    pass


def marker_line(kind, label):
    message = f"GTRADER_HOT_{kind}:{label}"
    size = len(message) + 1
    return f'write(2, "{message}\\n", {size}) = {size}'


def check_trace_files(paths, expected_windows=EXPECTED_WINDOWS, scheduled=False):
    if not paths:
        raise TraceViolation("missing per-thread trace files")
    completed = []
    owner_path = None
    sync_threads = set()
    for path in paths:
        inside = None
        for line_number, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
            if scheduled and INGRESS_WAL_SYNC.fullmatch(line):
                sync_threads.add(path)
            if "GTRADER_HOT_" in line:
                line = STDERR_DESCRIPTOR.sub("write(2, ", line)
                if owner_path is None:
                    owner_path = path
                elif owner_path != path:
                    raise TraceViolation(
                        f"markers span owner threads {owner_path.name} and {path.name}"
                    )
                if inside is None:
                    if not scheduled and len(completed) >= len(expected_windows):
                        raise TraceViolation(f"unexpected extra window at {path}:{line_number}")
                    label = SCHEDULED_WINDOWS[0] if scheduled else expected_windows[len(completed)]
                    if line != marker_line("BEGIN", label):
                        raise TraceViolation(f"malformed or out-of-order begin at {path}:{line_number}: {line}")
                    inside = label
                else:
                    if line != marker_line("END", inside):
                        raise TraceViolation(f"malformed or mismatched end at {path}:{line_number}: {line}")
                    completed.append(inside)
                    inside = None
                continue
            if inside is not None and not line.startswith(("--- SIG", "+++ exited")):
                raise TraceViolation(
                    f"forbidden syscall in owner window {inside} "
                    f"thread {path.name}:{line_number}: {line}"
                )
        if inside is not None:
            raise TraceViolation(f"unfinished owner window in {path}")
    if scheduled and len(completed) < 2:
        raise TraceViolation("missing repeated scheduled causal owner windows")
    if not scheduled and len(completed) != len(expected_windows):
        raise TraceViolation(
            f"expected exact windows {expected_windows}, found {tuple(completed)}"
        )
    if scheduled and not sync_threads.difference({owner_path}):
        raise TraceViolation("missing successful fills.gtw sync on a non-owner thread")
    return len(completed)


def run_trace(binary, inject, scheduled=False, hosted=False):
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
        scheduled = scheduled or hosted
        command = [
            strace, "-ff", "-qq", "-s", "256", "-o", str(prefix),
            "-e", "trace=%file,%desc,futex" if scheduled else "trace=%file,%desc",
            str(binary),
        ]
        if scheduled:
            command.insert(1, "-yy")
            command.append("owner-loop-hosted" if hosted else "owner-loop")
        result = subprocess.run(command, env=environment, capture_output=True,
                                text=True, timeout=60)
        if result.returncode:
            raise TraceViolation(
                f"fixture/strace exited {result.returncode}: {result.stderr[-1000:]}"
            )
        return check_trace_files(sorted(prefix.parent.glob("trace.*")), scheduled=scheduled)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--inject", action="store_true")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--scheduled", action="store_true")
    mode.add_argument("--hosted", action="store_true")
    args = parser.parse_args()
    try:
        windows = run_trace(args.binary, args.inject, args.scheduled, args.hosted)
    except (TraceViolation, subprocess.TimeoutExpired) as error:
        print(f"GRC2 hot-path trace failed: {error}", file=sys.stderr)
        return 1
    print(f"GRC2 hot-path trace passed: {windows} owner windows, zero traced storage syscalls")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
