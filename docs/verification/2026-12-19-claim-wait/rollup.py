"""Review retained 20/s G2W3 sample timings without treating a prefix as a run."""
import csv
import gzip
from bisect import bisect_left
from pathlib import Path


def summarize(path, seconds, expected):
    with gzip.open(path, "rt", encoding="ascii", newline="") as src:
        rows = [{k: int(v) for k, v in r.items()} for r in csv.DictReader(src)]
    if len(rows) != expected or not 0 < expected <= seconds * 20:
        raise ValueError(f"wrong row count in {path.name}")
    times = []
    previous = 0
    for i, r in enumerate(rows):
        due, start, end = (r[k] for k in ("scheduled_ns", "started_ns", "completed_ns"))
        if (r["completed_pairs"] != i + 1 or due != i * 50_000_000 or
                not max(previous, due) <= start < end or
                not 0 <= r["claim_fsync_ns"] <= r["claim_service_ns"] or
                r["rotations_finished"] != (2 * i + 1) // 4096):
            raise ValueError(f"inconsistent sample {i + 1}")
        times.append(end // 1_000_000)
        previous = end
    slow = max(rows, key=lambda r: r["completed_ns"] - r["started_ns"])
    print(path.name, len(times), "last_ms", times[-1],
          "slowest_pair", slow["completed_pairs"],
          "service_ns", slow["completed_ns"] - slow["started_ns"])
    if len(times) != seconds * 20:
        print("INCOMPLETE. No window verdict.")
        return
    windows = [bisect_left(times, t + 1000) - bisect_left(times, t)
               for t in range(seconds * 1000 - 999)]
    print("on_time", bisect_left(times, seconds * 1000),
          "minimum", min(windows), "first_ms", windows.index(min(windows)),
          "deficient", sum(n < 20 for n in windows), "of", len(windows))


if __name__ == "__main__":
    base = Path(__file__).parent
    for label, seconds, rows in (("a", 30, 28), ("b", 30, 600), ("b", 300, 2077),
                                 ("c", 30, 600), ("c", 300, 6000)):
        summarize(base / f"{label}-{seconds}.csv.gz", seconds, rows)
