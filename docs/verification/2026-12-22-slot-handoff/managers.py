"""300 s of overlapping owners, with a separate process exercising manager failures."""
from concurrent.futures import ThreadPoolExecutor
import csv
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from steady import analyze, capture


def overlap(runs, events):
    rows = [{k: int(v) for k, v in (item.split("=") for item in line.split())}
            for line in events.splitlines()]
    if len(rows) != 30 or len(runs) != 306:
        raise ValueError("incomplete series")
    origin = runs[0][1]+3_000_000_000
    finish = origin+300_000_000_000
    last = origin
    for i, row in enumerate(rows):
        if (row["round"] != i or row["revision"] != 1+2*(i+1)+(i+1)//2
                or not last <= row["begin"] < row["end"] <= finish):
            raise ValueError(row)
        last = row["end"]
    minute = 60_000_000_000
    base = rows[0]["begin"]-minute
    if base < origin or base+3*minute > finish or last > base+2*minute:
        raise ValueError("missing flanking minutes or slow fault schedule")
    phases = [dict(accepted=0, rejected=0, oldest_ns=0) for _ in range(3)]
    counts = [0]*len(rows)
    for path, start in runs:
        if start >= base+3*minute:
            continue
        with path.open() as stream:
            reader = csv.reader(stream)
            for _ in range(3):
                next(reader)
            i = 0
            for r in reader:
                done = start+int(r[3])
                if done < base:
                    continue
                index = (done-base)//minute
                if index >= 3:
                    break
                phase = phases[index]
                admitted = int(r[7]) > 0
                phase["accepted" if admitted else "rejected"] += 1
                phase["oldest_ns"] = max(phase["oldest_ns"], int(r[9]))
                while i < len(rows) and done >= rows[i]["end"]:
                    i += 1
                if i < len(rows) and done >= rows[i]["begin"] and admitted:
                    counts[i] += 1
    return dict(minutes=phases, completed=counts, empty_windows=counts.count(0),
                round_us=[(r["end"]-r["begin"])//1000 for r in rows])


if __name__ == "__main__":
    build = Path(sys.argv[1]).resolve(strict=True)
    with TemporaryDirectory() as tmp, ThreadPoolExecutor(max_workers=1) as pool:
        peers = pool.submit(capture, build / "gtrader_memory_sidecar_flow_v1_test",
                            Path(tmp), False, 306, lead=0.90)
        time.sleep(155)
        observations = subprocess.check_output([build / "gtrader_memory_generation_v1_test",
                                                "--managers"], text=True, timeout=120)
        series = peers.result()
        print(json.dumps(dict(**analyze(series), **overlap(series, observations))))
