"""Secondary analysis only. Use the same 90 s around the scheduled fault series."""
import csv
import json
from pathlib import Path
import sys

from paired import plateau
from steady import analyze


def inspect(folder):
    samples = json.loads((folder/"runs").read_text())
    starts = [s["pressure_start_ns"] for s in samples]
    if len(starts) != 306:
        raise ValueError("short run")
    runs = [(folder/f"{i}.csv", t) for i,t in enumerate(starts)]
    # Include three neighbours before and after. Same range for both runs.
    left, right = 137,233
    origin = starts[left]+3_000_000_000
    finish = origin+90_000_000_000
    drift = max(abs(t-starts[0]-i*10**9) for i,t in enumerate(starts) if left <= i < right)
    if drift > 100_000_000 or min(starts[right:]) < finish:
        raise ValueError("local schedule invalid")
    # Check for stragglers from earlier owners instead of assuming none.
    for path,t in runs[:left]:
        with path.open() as f:
            header = next(csv.DictReader(f))
            if t+max(int(header["drained_ns"]), 2_000_000_000) >= origin:
                raise ValueError("check earlier owner")
        with path.open("rb") as f:
            f.seek(-512,2)
            if t+int(f.readlines()[-1].split(b",")[3]) >= origin:
                raise ValueError("late owner")
    r = analyze(runs[left:right], diagnostics=True)
    if r["max_release_error_ns"] > 100_000_000:
        raise ValueError("local release error")
    events = folder/"events"
    if events.exists():
        windows = [{k:int(v) for k,v in (item.split("=") for item in line.split())}
                   for line in events.read_text().splitlines()]
        if len(windows) != 30 or any(not origin <= row["begin"] < row["end"] < finish
                                     or row["round"] != i or row["revision"] != 1+2*(i+1)+(i+1)//2
                                     for i,row in enumerate(windows)):
            raise ValueError("fault coverage")
    for sample,n in zip(samples[left:right],r.pop("by_owner")):
        if sum(v for k,v in sample.items() if k.startswith("reject_")) != n:
            raise ValueError("phase counts")
    r.update({k:sum(s[k] for s in samples[left:right]) for k in samples[0] if k.startswith("reject_")})
    i = max(range(left,right),key=lambda i:samples[i]["max_sync"])
    r.update(worst_owner=i, sync_ns=samples[i]["max_sync"], plateau=plateau(runs[i][0]))
    return r


if __name__ == "__main__":
    print(json.dumps(inspect(Path(sys.argv[1]))))
