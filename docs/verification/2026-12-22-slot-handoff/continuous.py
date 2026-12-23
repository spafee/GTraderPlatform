"""Overlap independent single-owner loads on one host. Check actual clock coverage."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import csv
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-22-memory-pressure"))
from pressure import check


def capture(binary, folder, count, spacing):
    runs = []
    start = time.monotonic()
    try:
        for i in range(count):
            time.sleep(max(0, start + i * spacing - time.monotonic()))
            if sum(proc.poll() is None for _, proc in runs) >= 5:
                raise RuntimeError("load generators fell behind")
            path = folder / f"{i}.csv"
            with path.open("w") as stream:
                proc = subprocess.Popen([binary, "--pressure-long", "normal", "4095", "20000"],
                                        stdout=stream, stderr=subprocess.PIPE, text=True)
            runs.append((path, proc))
        result = []
        for path, proc in runs:
            _, err = proc.communicate(timeout=30)
            if proc.returncode:
                raise RuntimeError((path, proc.returncode, err))
            result.append((path, int(dict(line.split("=") for line in err.splitlines())["pressure_start_ns"])))
        return result
    finally:
        for _, proc in runs:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


def loaded(binary, folder):
    with ThreadPoolExecutor(max_workers=1) as pool:
        origin = time.monotonic()
        peers = pool.submit(capture, binary, folder, 34, 1.0)
        trials = []
        for delay in (3, 13, 23):
            time.sleep(max(0, origin+delay-time.monotonic()))
            result = subprocess.run([binary, "--slot-crash"], text=True, capture_output=True,
                                    check=True, timeout=90)
            trials.append(parse_fault(result.stdout))
        return peers.result(), trials


def parse_fault(line):
    row = {k: int(v) for k, v in (field.split("=") for field in line.split())}
    times = [row[k+"_ns"] for k in ("stopped", "evidence", "rebuilt", "caught_up", "verified")]
    if (row["slots"] != 65536 or row["tail"] != 1024 or
            not 0 < times[0] or times != sorted(times)):
        raise ValueError(row)
    return dict(row, peer_starts=0, peer_completions=0)


def analyze(runs, trials=(), duration_key="verified_ns"):
    # Use the same host's monotonic clock. Keep startup, final partial
    # second and post-input drain outside the full-second counts.
    origin = min(t for _, t in runs)
    second = 10**9
    finish = max(t for _, t in runs) + 65536 * 20000
    seconds = (finish-origin)//second
    starts, admitted, confirmed = Counter(), Counter(), Counter()
    active = set()
    peaks, ages, totals, refusals = [], [], [], []
    for path, t in runs:
        summary = check(path, "normal", 4095, 20000, 65536)
        peaks.append(summary["max_pending"])
        ages.append(summary["max_age_ns"])
        totals.append(summary["verified_facts"])
        refusals.append(summary["rejected"])
        previous = 0
        with path.open() as stream:
            reader = csv.reader(stream)
            for _ in range(3):
                next(reader)
            for row in reader:
                start = t-origin+int(row[2])
                done = t-origin+int(row[3])
                starts[start//second] += 1
                active.add(start//10_000_000)
                admitted[done//second] += int(row[7]) > 0
                for trial in trials:
                    fault = trial["fault_ns"]-origin
                    if fault <= start < fault+trial[duration_key]:
                        trial["peer_starts"] += 1
                    if fault <= done < fault+trial[duration_key] and int(row[7]):
                        trial["peer_completions"] += 1
                delivered = int(row[5])
                confirmed[done//second] += delivered-previous
                previous = delivered
    def rates(counts):
        values = [counts[i] for i in range(seconds)]
        return dict(minimum=min(values), mean=sum(values)/seconds, maximum=max(values))
    if any(not t["peer_starts"] or not t["peer_completions"] for t in trials):
        raise ValueError("no overlapping peer load")
    return dict(faults=trials, runs=len(runs), seconds=seconds, starts=rates(starts), accepted=rates(admitted),
                sampled_ack_facts=rates(confirmed),
                empty_10ms=sum(i not in active for i in range(100*seconds)),
                max_per_owner_pending=max(peaks), max_age_ns=max(ages),
                verified=sum(totals), rejected=sum(refusals), throttled=sum(n>0 for n in refusals))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--runs", type=int, default=40, choices=range(3, 101))
    parser.add_argument("--spacing-ms", type=int, default=800, choices=(600, 800, 1000))
    parser.add_argument("--crash-load", action="store_true",
                        help="fixed 34 peers, 1 s spacing, three full-slot crashes")
    args = parser.parse_args()
    with TemporaryDirectory() as directory:
        binary = args.binary.resolve(strict=True)
        if args.crash_load:
            runs, faults = loaded(binary, Path(directory))
        else:
            runs = capture(binary, Path(directory), args.runs, args.spacing_ms/1000)
            faults = []
        print(json.dumps(analyze(runs, faults)))
