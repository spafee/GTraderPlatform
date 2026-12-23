"""Release preallocated owners once per second, compare writer scheduling."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import argparse
import csv
import json
import select
import subprocess
import sys
import time
from tempfile import TemporaryDirectory

from continuous import check


def capture(binary, folder, utility, count=96, *, lead=0.65, on_captured=None, telemetry=None):
    children = []
    def release(proc, when):
        time.sleep(max(0, when-time.monotonic()))
        proc.stdin.write("G")
        proc.stdin.flush()

    # Allow initialization of the next owner to overlap a pending release.
    dispatcher = ThreadPoolExecutor(max_workers=1) if lead>1 else None
    launches = []
    origin = time.monotonic() + lead
    try:
        for i in range(count):
            deadline = origin+i
            time.sleep(max(0, deadline-lead-time.monotonic()))
            if sum(p.poll() is None for p, _ in children) >= 5:
                raise RuntimeError("too many overlapping workers")
            path = folder / f"{i}.csv"
            with path.open("w") as stream:
                p = subprocess.Popen([binary, "--steady-utility" if utility else "--steady",
                                      "normal", "4095", "20000"], stdin=subprocess.PIPE,
                                     stdout=stream, stderr=subprocess.PIPE, text=True)
            children.append((p, path))
            if not select.select([p.stderr], [], [], 20)[0] or p.stderr.readline() != "ready\n":
                raise RuntimeError("worker failed to initialize")
            if i == 0:
                # A slow first launch must not create a burst of catch-up owners.
                origin = deadline = max(deadline, time.monotonic())
            if dispatcher:
                launches.append(dispatcher.submit(release, p, deadline))
            else:
                release(p, deadline)
        for launch in launches:
            launch.result()
        runs = []
        for p, path in children:
            _, err = p.communicate(timeout=30)
            if p.returncode:
                raise RuntimeError(err)
            fields = {key: int(val) for key, val in (line.split("=") for line in err.splitlines())}
            if telemetry is not None:
                telemetry.append(fields)
            start = fields["pressure_start_ns"]
            runs.append((path, start))
        if on_captured:
            on_captured(runs)
        drift = max(abs(t-runs[0][1]-i*10**9) for i, (_, t) in enumerate(runs))
        if drift > 100_000_000:
            raise ValueError(f"release drift {drift} ns exceeds 100 ms")
        return runs
    finally:
        if dispatcher:
            dispatcher.shutdown(wait=True, cancel_futures=True)
        for p, _ in children:
            if p.poll() is None:
                p.kill()
                p.wait()


def analyze(runs, *, diagnostics=False):
    # Ignore three seconds of ramp-up and leave three full release intervals
    # out at the end. The windows are based on observed monotonic starts.
    origin = runs[0][1] + 3*10**9
    seconds = len(runs)-6
    ticks = [0]*(seconds*100)
    accepted, ack = [0]*seconds, [0]*seconds
    age = depth = refusals = 0
    verified = 0
    rejected = [0]*seconds
    entries = high = bursts = stalled = 0
    per_owner = []
    for path, t in runs:
        r = check(path, "normal", 4095, 20000, 65536)
        verified += r["verified_facts"]
        per_owner.append(r["rejected"])
        refusing = False
        prior_depth = 0
        recent = [None]*2048
        previous = 0
        with path.open() as stream:
            reader = csv.reader(stream)
            for _ in range(3):
                next(reader)
            for row in reader:
                tick = (t+int(row[2])-origin)//10**7
                if 0 <= tick < len(ticks):
                    ticks[tick] += 1
                index = (t+int(row[3])-origin)//10**9
                delivered = int(row[5])
                if 0 <= index < seconds:
                    accepted[index] += int(row[7]) > 0
                    refusals += int(row[7]) == 0
                    ack[index] += delivered-previous
                    age = max(age, int(row[9]))
                    depth = max(depth, int(row[6]))
                if diagnostics and r["rejected"]:
                    # Compare the preceding 2048 attempts with the 40.96 ms schedule.
                    slot = int(row[0]) % 2048
                    at = int(row[2])
                    old = recent[slot]
                    if not int(row[7]) and not refusing:
                        entries += 1
                        high += prior_depth >= 4095
                        if old is not None:
                            bursts += at-old[0] < 30_000_000
                            stalled += delivered-old[1] <= 32
                    refusing = not int(row[7])
                    if refusing and 0 <= index < seconds:
                        rejected[index] += 1
                    prior_depth = int(row[6])
                    recent[slot] = (at, delivered)
                previous = delivered
    extra = {}
    if diagnostics:
        if sum(rejected) != refusals:
            raise ValueError("rejection counts disagree")
        extra = dict(episodes=entries, prior_high=high, fast_arrivals=bursts,
                     flat_ack=stalled, by_owner=per_owner,
                     minute_counts=[(sum(accepted[i:i+60]), sum(rejected[i:i+60]))
                                    for i in range(0,seconds,60)])
    return dict(**extra, seconds=seconds, attempts=sum(ticks), accepted=sum(accepted),
                min_accepted=min(accepted), ack_facts=sum(ack), rejected=refusals,
                empty_10ms=ticks.count(0), peak_age_ns=age, max_pending=depth,
                verified_including_tails=verified,
                max_release_error_ns=max(abs(t-runs[0][1]-i*10**9)
                                         for i, (_, t) in enumerate(runs)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--reverse", action="store_true")
    args = parser.parse_args()
    for utility in (args.reverse, not args.reverse):
        with TemporaryDirectory() as folder:
            runs = capture(args.binary.resolve(strict=True), Path(folder), utility)
            print(json.dumps(dict(utility=utility, **analyze(runs))), flush=True)
