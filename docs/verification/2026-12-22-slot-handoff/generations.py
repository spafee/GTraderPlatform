"""Overlapping 180-second peer load and repeated fixed-capacity account handoffs."""
from concurrent.futures import ThreadPoolExecutor
import csv
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import time

from steady import analyze, capture


def measure(runs, samples, burst=False):
    results = analyze(runs)
    if not samples:
        return results
    rows = [dict(field.split("=") for field in line.split()) for line in samples.splitlines()]
    rows = [{k: int(v) for k, v in r.items()} for r in rows]
    origin = runs[0][1] + 3_000_000_000
    seconds = 36 if burst else 180
    finish = origin + seconds*10**9
    if len(rows) != 21 or results["seconds"] != seconds:
        raise ValueError("short series")
    windows = []
    for i, r in enumerate(rows):
        if (r["generation"] != i or r["position"] != (i+1)*8192 or
                r["paused"] != (0 if burst else i % 2) or not origin <= r["begin"] < r["fault"] < r["sealed"] < finish
                or not r["first"] < r["fault"] or r["peak"] > 2*8192 or r["retries"]):
            raise ValueError(r)
        if i:
            old = rows[i-1]
            if not old["sealed"] <= r["first"]:
                raise ValueError("successor active before seal")
            windows.append((old["fault"], r["first"], "restart"))
        # Compare equal 150 ms intervals relative to the writer becoming ready.
        # The first epoch has no preceding failure and is excluded.
        if i and not burst:
            windows.append((r["begin"], r["begin"]+150_000_000,
                            "stalled" if r["paused"] else "normal"))
    # Restart overlaps the writer's first 150 ms. Count the two families separately.
    groups = {}
    for name in ("restart", "stalled", "normal"):
        spans = [(a,b) for a,b,k in windows if k == name]
        if not spans:
            continue
        if any(a >= b for a,b in spans) or any(x[1] > y[0] for x,y in zip(spans, spans[1:])):
            raise ValueError("invalid windows")
        groups[name] = ([a for a,b in spans], [b for a,b in spans], [0]*len(spans))
    for path, start in runs:
        # Each owner's completions are ordered. Advance a cursor per family
        # instead of comparing every pulse with all forty intervals.
        relevant = [[left,right,totals,0] for left,right,totals in groups.values()]
        with path.open() as stream:
            reader = csv.reader(stream)
            for _ in range(3):
                next(reader)
            for r in reader:
                if int(r[7]) == 0:
                    continue
                done = start + int(r[3])
                for cursor in relevant:
                    left,right,totals,i = cursor
                    while i < len(right) and done >= right[i]:
                        i += 1
                        cursor[3] = i
                    if i < len(left) and left[i] <= done:
                        totals[i] += 1
    for name,(left,right,totals) in groups.items():
        if not min(totals):
            raise ValueError("missing background completions")
        results[name] = dict(peer_accepted=totals, duration_us=[(b-a)//1000 for a,b in zip(left,right)])
    results["progress_during_stall"] = [r["progress"] for r in rows if r["paused"]]
    results["seal_us"] = [(r["sealed"]-r["fault"])//1000 for r in rows]
    return results


def run(build, folder, faults, burst=False):
    with ThreadPoolExecutor(max_workers=1) as pool:
        start = time.monotonic()
        workers = pool.submit(capture, build / "gtrader_memory_sidecar_flow_v1_test",
                              folder, False, 42 if burst else 186)
        samples = ""
        if faults or burst:
            time.sleep(max(0, start+6-time.monotonic()))
            samples = subprocess.check_output([build / "gtrader_memory_generation_v1_test",
                                               "--full" if burst else "--paced"], text=True, timeout=245)
        return workers.result(), samples


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--faults", action="store_true")
    modes.add_argument("--burst", action="store_true",
                       help="no idle interval, kill a second process during every repair")
    args = parser.parse_args()
    with TemporaryDirectory() as tmp:
        runs, samples = run(args.build.resolve(strict=True), Path(tmp), args.faults, args.burst)
        print(json.dumps(measure(runs, samples, args.burst)))
