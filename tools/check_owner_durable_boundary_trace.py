#!/usr/bin/env python3
"""Prove owner storage isolation and background durable syncs with Linux strace."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


class TraceViolation(RuntimeError):
    pass


OWNER_LABELS = ("business_route", "business_projection", "ingress_owner")
WORKER_LABELS = ("grc1_sync", "gro2_sync", "ingress_sync")
MARKER = re.compile(r'^write\(2, "GTRADER_HOT_(BEGIN|END|WORKER):([a-z0-9_]+)\\n", (\d+)\) = (\d+)$')
SYNC = re.compile(r'^(?:fsync|fdatasync)\([^\n]*\)\s+=\s+0$')


def check_trace_files(paths: list[Path]) -> int:
    if not paths:
        raise TraceViolation("missing per-thread trace files")
    owners = {}
    workers = {}
    for path in paths:
        active = None
        pending_sync = None
        for number, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
            if "GTRADER_HOT_" in line:
                match = MARKER.fullmatch(line)
                if not match:
                    raise TraceViolation(f"malformed marker {path}:{number}: {line}")
                kind, label, length, returned = match.groups()
                expected = len(f"GTRADER_HOT_{kind}:{label}\n")
                if int(length) != expected or int(returned) != expected:
                    raise TraceViolation(f"malformed marker length {path}:{number}")
                if pending_sync is not None:
                    raise TraceViolation(f"missing worker fsync after {pending_sync}")
                if kind == "BEGIN":
                    if label not in OWNER_LABELS or active is not None or label in owners:
                        raise TraceViolation(f"unexpected owner begin {path}:{number}")
                    owners[label] = path
                    active = label
                elif kind == "END":
                    if active != label:
                        raise TraceViolation(f"unexpected owner end {path}:{number}")
                    active = None
                else:
                    if label not in WORKER_LABELS or active is not None:
                        raise TraceViolation(f"unexpected worker marker {path}:{number}")
                    if label in workers and workers[label] != path:
                        raise TraceViolation(f"worker sync spans threads: {label}")
                    workers[label] = path
                    pending_sync = label
                continue
            if active is not None:
                raise TraceViolation(
                    f"forbidden syscall in owner window {active} "
                    f"thread {path.name}:{number}: {line}"
                )
            if pending_sync is not None:
                if not SYNC.fullmatch(line):
                    raise TraceViolation(
                        f"worker marker {pending_sync} not followed by successful "
                        f"sync at {path}:{number}: {line}"
                    )
                pending_sync = None
        if active is not None:
            raise TraceViolation(f"unfinished owner window {active} in {path}")
        if pending_sync is not None:
            raise TraceViolation(f"missing worker fsync after {pending_sync}")
    if set(owners) != set(OWNER_LABELS):
        raise TraceViolation(f"missing owner windows: {set(OWNER_LABELS)-set(owners)}")
    if owners["business_route"] != owners["business_projection"]:
        raise TraceViolation("business owner windows span threads")
    if owners["business_route"] == owners["ingress_owner"]:
        raise TraceViolation("business and Ingress owner share a thread")
    if set(workers) != set(WORKER_LABELS):
        raise TraceViolation(f"missing worker syncs: {set(WORKER_LABELS)-set(workers)}")
    if any(path in owners.values() for path in workers.values()):
        raise TraceViolation("worker sync attributed to owner thread")
    print("owner TIDs: " + ", ".join(
        f"{label}={owners[label].name.rsplit('.', 1)[-1]}"
        for label in OWNER_LABELS))
    print("worker sync TIDs: " + ", ".join(
        f"{label}={workers[label].name.rsplit('.', 1)[-1]}"
        for label in WORKER_LABELS))
    return len(owners)


def run_trace(binary: Path, inject_owner: str) -> int:
    executable = shutil.which("strace")
    if executable is None:
        raise TraceViolation("strace is required; no trace was run")
    if not binary.is_file():
        raise TraceViolation(f"missing fixture binary: {binary}")
    with tempfile.TemporaryDirectory(prefix="gtrader-owner-durable-trace-") as directory:
        prefix = Path(directory) / "trace"
        environment = dict(os.environ)
        environment["GTRADER_TRACE_OWNER_BOUNDARY"] = "1"
        if inject_owner == "none":
            environment.pop("GTRADER_TRACE_INJECT_OWNER", None)
        else:
            environment["GTRADER_TRACE_INJECT_OWNER"] = inject_owner
        result = subprocess.run(
            [executable, "-ff", "-qq", "-s", "256", "-o", str(prefix),
             "-e", "trace=%file,%desc", str(binary)],
            env=environment, capture_output=True, text=True, timeout=60,
            check=False,
        )
        if result.returncode:
            raise TraceViolation(f"fixture/strace exit {result.returncode}: "
                                 f"{result.stderr[-1000:]}")
        return check_trace_files(sorted(prefix.parent.glob("trace.*")))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--inject-owner", choices=("business", "ingress", "none"),
                        default="none")
    args = parser.parse_args()
    try:
        count = run_trace(args.binary, args.inject_owner)
    except (TraceViolation, subprocess.TimeoutExpired) as error:
        print(f"Owner/durable trace failed: {error}", file=sys.stderr)
        return 1
    print(f"Owner/durable trace passed: {count} owner windows, "
          "three background sync attributions")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
