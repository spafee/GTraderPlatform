#!/usr/bin/env python3
"""Verify the GRO2 prefix-cost CLI reports measured reads for each phase."""

import argparse
import re
import subprocess


def phase_counters(output: str, phase: str) -> tuple[int, int]:
    match = re.search(
        rf"^phase={phase} .*pread_calls_total=(\d+) pread_bytes_total=(\d+)$",
        output,
        re.MULTILINE,
    )
    assert match, f"{phase} did not report measured pread counters:\n{output}"
    return int(match.group(1)), int(match.group(2))


parser = argparse.ArgumentParser()
parser.add_argument("--binary", required=True)
args = parser.parse_args()
result = subprocess.run(
    [args.binary, "--fixed", "2", "2"],
    check=True,
    capture_output=True,
    text=True,
    timeout=30,
)

scan_calls, scan_bytes = phase_counters(result.stdout, "fixed_prefix_validation")
assert scan_calls >= 2 and scan_bytes >= 1616, (scan_calls, scan_bytes)
for phase in ("ready_append", "unknown_append"):
    calls, read_bytes = phase_counters(result.stdout, phase)
    assert calls > 0 and read_bytes > 0, (phase, calls, read_bytes)
