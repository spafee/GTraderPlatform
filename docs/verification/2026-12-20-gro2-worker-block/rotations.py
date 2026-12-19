"""Report the two 300 s follow-ups by completed rotation count."""
from collections import Counter
import csv
import gzip
from statistics import median

from compare import ROOT, check


def summarize(rows):
    check(len(rows) == 6000, "missing completion")
    durations = []
    for rotation, count in enumerate((2048, 2048, 1904)):
        group, rows = rows[:count], rows[count:]
        check(all(r["rotations_finished"] == rotation for r in group), rotation)
        ns = [r["completed_ns"] - r["started_ns"] for r in group]
        archive = [r["gro2_archive_validation_ns"] for r in group]
        sizes = Counter(r["gro2_archive_bytes_read"] for r in group)
        typical, observed = sizes.most_common(1)[0]
        check(observed == count - int(rotation != 0), (rotation, sizes))
        if rotation:
            check(group[0]["gro2_archive_bytes_read"] > typical, "missing transition")
        durations.append((rotation, count, typical, median(ns), median(archive),
                          sum(t > 50_000_000 for t in ns)))
    return durations


def main():
    runs = {f"full{n}-41527-C-300": [] for n in (1, 2)}
    with gzip.open(ROOT / "pairs.csv.gz", "rt", newline="") as source:
        for row in csv.DictReader(source):
            name = row.pop("run")
            if name in runs:
                runs[name].append({key: int(v) for key, v in row.items()})
    for name, rows in runs.items():
        for rotation, count, size, pair, archive, slow in summarize(rows):
            print(f"| {name[4]} | {rotation} | {count} | {size:,} | "
                  f"{pair / 1e6:.2f} | {archive / 1e6:.2f} | {slow} |")


if __name__ == "__main__":
    main()
