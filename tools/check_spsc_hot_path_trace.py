#!/usr/bin/env python3
"""Check one migrated SPSC owner window in a Linux per-thread syscall trace."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


class TraceViolation(RuntimeError):
    pass


def marker_line(kind: str, label: str) -> str:
    message = f"GTRADER_SPSC_{kind}:{label}"
    size = len(message) + 1
    return f'write(2, "{message}\\n", {size}) = {size}'


def check_trace_files(paths: list[Path], label: str) -> int:
    if not paths:
        raise TraceViolation("missing per-thread trace files")
    owner = None
    phase = 0
    for path in paths:
        inside = False
        for number, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
            if "GTRADER_SPSC_" in line:
                if owner is None:
                    owner = path
                elif owner != path:
                    raise TraceViolation("markers span owner threads")
                expected = marker_line("BEGIN" if phase == 0 else "END", label)
                if phase >= 2 or line != expected:
                    raise TraceViolation(f"malformed or extra marker {path}:{number}: {line}")
                inside = phase == 0
                phase += 1
                continue
            if inside:
                raise TraceViolation(
                    f"forbidden syscall in owner window {label} "
                    f"thread {path.name}:{number}: {line}"
                )
        if inside:
            raise TraceViolation(f"unfinished owner window in {path}")
    if phase != 2:
        raise TraceViolation(f"expected one complete {label} window; found {phase} markers")
    return 1


def run_trace(binary: Path, label: str, inject: bool) -> int:
    executable = shutil.which("strace")
    if executable is None:
        raise TraceViolation("strace is required; no trace was run")
    if not binary.is_file():
        raise TraceViolation(f"missing fixture binary: {binary}")
    with tempfile.TemporaryDirectory(prefix="gtrader-spsc-trace-") as directory:
        prefix = Path(directory) / "trace"
        environment = dict(os.environ)
        environment["GTRADER_SPSC_TRACE_WINDOW"] = label
        if inject:
            environment["GTRADER_SPSC_TRACE_INJECT_IO"] = "1"
        else:
            environment.pop("GTRADER_SPSC_TRACE_INJECT_IO", None)
        result = subprocess.run(
            [executable, "-ff", "-qq", "-s", "256", "-o", str(prefix),
             "-e", "trace=%file,%desc,futex" if label == "scheduled_strategy_owner"
             else "trace=%file,%desc", str(binary)],
            env=environment, capture_output=True, text=True, timeout=60,
            check=False,
        )
        if result.returncode:
            raise TraceViolation(f"fixture/strace exit {result.returncode}: "
                                 f"{result.stderr[-1000:]}")
        return check_trace_files(sorted(prefix.parent.glob("trace.*")), label)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--window", required=True,
                        choices=("bridge_take_apply", "bridge_revocation_apply",
                                 "gateway_claim", "strategy_owner",
                                 "scheduled_strategy_owner", "cancel_owner_apply"))
    parser.add_argument("--inject", action="store_true")
    args = parser.parse_args()
    try:
        count = run_trace(args.binary, args.window, args.inject)
    except (TraceViolation, subprocess.TimeoutExpired) as error:
        print(f"SPSC hot-path trace failed: {error}", file=sys.stderr)
        return 1
    print(f"SPSC hot-path trace passed: {count} owner window, zero traced storage syscalls")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
