#!/usr/bin/env python3
"""Check GRC2 owner-thread trace windows under Linux strace.

The fixture writes test-only stderr markers. A separate trace file per thread
keeps the background journal worker's legitimate storage calls out of the
business owner's windows.
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


BEGIN = "GTRADER_HOT_BEGIN"
END = "GTRADER_HOT_END"


class TraceViolation(RuntimeError):
    pass


def check_trace_files(paths, minimum_windows):
    if not paths:
        raise TraceViolation("missing per-thread trace files")
    windows = 0
    for path in paths:
        inside = False
        for line_number, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
            is_marker_write = line.lstrip().startswith('write(2, "GTRADER_HOT_')
            if BEGIN in line and is_marker_write:
                if inside:
                    raise TraceViolation(f"nested owner window at {path}:{line_number}")
                inside = True
                continue
            if END in line and is_marker_write:
                if not inside:
                    raise TraceViolation(f"unmatched end marker at {path}:{line_number}")
                inside = False
                windows += 1
                continue
            if inside and not line.startswith(("--- SIG", "+++ exited")):
                raise TraceViolation(
                    f"forbidden syscall in owner thread {path.name}:{line_number}: {line}"
                )
        if inside:
            raise TraceViolation(f"unfinished owner window in {path}")
    if windows < minimum_windows:
        raise TraceViolation(
            f"expected at least {minimum_windows} owner windows, found {windows}"
        )
    return windows


def run_trace(binary, inject):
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
        command = [
            strace, "-ff", "-qq", "-s", "256", "-o", str(prefix),
            "-e", "trace=%file,%desc", str(binary),
        ]
        result = subprocess.run(command, env=environment, capture_output=True,
                                text=True, timeout=60)
        if result.returncode:
            raise TraceViolation(
                f"fixture/strace exited {result.returncode}: {result.stderr[-1000:]}"
            )
        return check_trace_files(sorted(prefix.parent.glob("trace.*")), 5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--inject", action="store_true")
    args = parser.parse_args()
    try:
        windows = run_trace(args.binary, args.inject)
    except (TraceViolation, subprocess.TimeoutExpired) as error:
        print(f"GRC2 hot-path trace failed: {error}", file=sys.stderr)
        return 1
    print(f"GRC2 hot-path trace passed: {windows} owner windows, zero traced storage syscalls")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
