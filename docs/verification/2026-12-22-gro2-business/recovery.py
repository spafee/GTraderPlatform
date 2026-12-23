"""Repeat the three local recovery controls. Report snapshot time only."""
import argparse
from pathlib import Path
import re
from statistics import median
import subprocess

CASES = {
    "retained": ("retained-gro2-recovery", 2),
    "rotation": ("rotation-crash", 0),
    "torn_tail": ("process-crash-under-load", 0),
}


def run(program, scenario):
    command, fills = CASES[scenario]
    result = subprocess.run([program, "owner-loop-group-" + command],
                            capture_output=True, text=True, timeout=120)
    if result.returncode:
        raise RuntimeError((scenario, result.returncode, result.stderr[-1024:]))
    lines = [line for line in result.stderr.splitlines()
             if line.startswith("gro2_settlement_reconstruction ")]
    if len(lines) != 1:
        raise ValueError((scenario, lines))
    match = re.fullmatch(r"gro2_settlement_reconstruction scenario=(\w+) snapshot_ns=(\d+) fills=(\d+)",
                         lines[0])
    if not match or match[1] != scenario or int(match[3]) != fills or int(match[2]) <= 0:
        raise ValueError((scenario, lines))
    return int(match[2])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("program", type=Path)
    parser.add_argument("--rounds", type=int, default=5, choices=range(1, 51))
    args = parser.parse_args()
    samples = {key: [] for key in CASES}
    for _ in range(args.rounds):
        for case in samples:
            samples[case].append(run(args.program.resolve(strict=True), case))
    for case, times in samples.items():
        print(case, "rounds", len(times), "median_ns", median(times), "max_ns", max(times))
