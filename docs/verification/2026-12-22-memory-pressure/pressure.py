"""Run the offline matrix sequentially. Discard each raw trace after validation."""
import argparse
import csv
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-18-steady-sidecar"))
from verify import verify

BASE = [("normal", 4095, ns) for ns in (125000, 50000, 20000, 10000, 5000, 2500)]
FAULTS = [("pause", 4095, 50000), ("pause", 4095, 40000),
          ("overload", 4095, 125000), ("overload", 12287, 125000)]
DETAIL = [("normal", 4095, ns) for ns in (10000, 8000, 6667, 5714, 5000)]
DETAIL += [("normal", 24575, 5000)]


def check(path, mode, high, ns, attempts):
    if not __debug__:
        raise RuntimeError("verification needs assertions")
    r = verify(path, pressure=True, interval_ns=ns, attempts=attempts)
    if (r["mode"], r["high"]) != (mode, high):
        raise ValueError("wrong pressure scenario")
    del r["file"]
    return r


def run(build, rounds, detail, paired):
    exe = build / "gtrader_memory_sidecar_flow_v1_test"
    for trial in range(rounds):
        if not detail and not paired:
            for profile in ("benchmark", "bounded-million"):
                text = subprocess.check_output([build / "gtrader_memory_scale_v1_test",
                                                "--" + profile], text=True, timeout=90)
                rows = list(csv.DictReader(text.splitlines()))
                if len(rows) != 12 or sum(r["stage"] == "round_trip" for r in rows) != 3:
                    raise ValueError("incomplete memory run")
                print(json.dumps(dict(trial=trial, profile=profile, stages=rows)))
        if paired:
            # Reverse size order on alternate runs. Compare equal target rates.
            sizes = [False, True] if trial % 2 == 0 else [True, False]
            cases = [("normal", 4095, ns, size) for ns in (20000, 12500, 10000)
                     for size in sizes] + [("pause", 4095, 62500, False)]
        else:
            cases = [(*case, detail) for case in (DETAIL if detail else BASE + FAULTS)]
        for mode, high, ns, extended in cases:
            with TemporaryDirectory() as folder:
                path = Path(folder) / "pressure.csv"
                with path.open("w") as out:
                    command = [exe, "--pressure-long" if extended else "--pressure",
                               mode, str(high), str(ns)]
                    proc = subprocess.run(command, stdout=out, stderr=subprocess.PIPE,
                                          text=True, timeout=120)
                if proc.returncode:
                    raise RuntimeError((proc.args, proc.returncode, proc.stderr[-1024:]))
                row = check(path, mode, high, ns, 65536 if extended else 48000)
                timing = dict(line.split("=") for line in proc.stderr.splitlines())
                if set(timing) != {"reopen_and_compare_ns", "pressure_start_ns"}:
                    raise ValueError(proc.stderr)
                for key, duration in timing.items():
                    if int(duration) <= 0:
                        raise ValueError(proc.stderr)
                    row[key] = int(duration)
                print(json.dumps(dict(trial=trial, **row)), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--rounds", type=int, choices=range(1, 21), default=3)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--detail", action="store_true")
    group.add_argument("--paired", action="store_true")
    args = parser.parse_args()
    run(args.build.resolve(strict=True), args.rounds, args.detail, args.paired)
