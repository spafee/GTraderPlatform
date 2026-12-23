"""Read triples of completed trace, observer A and observer B files."""
import re
import sys
from pathlib import Path


def read_gaps(path):
    header, *body = path.read_text().splitlines()
    tag, first, last = header.split()
    if tag != "range" or int(first) >= int(last):
        raise ValueError(path)
    gaps = [tuple(map(int, line.split())) for line in body]
    if any(not (int(first) <= a < b <= int(last) and b - a >= 1_000_000)
           for a, b in gaps):
        raise ValueError(path)
    return int(first), int(last), gaps


def analyze(paths):
    slow = low_cpu = extreme = 0
    offsets = (-50_000_000, 0, 50_000_000)
    counts = dict.fromkeys(offsets, 0)
    for i in range(0, len(paths), 3):
        trace, a, b = paths[i:i + 3]
        text = trace.read_text()
        rows = re.findall(r"^slow_ns=([0-9,]+)$", text, re.M)
        if (re.findall(r"\bms_count=(\d+)", text) != [str(len(rows))]
                or "sample=" not in text or "service_max_ns=" not in text):
            raise ValueError(f"incomplete or uninstrumented trace {trace}")
        start_a, end_a, gaps_a = read_gaps(a)
        start_b, end_b, gaps_b = read_gaps(b)
        for row in rows:
            start, end, owner, receiver = map(int, row.split(","))
            elapsed = end - start
            if (start + min(offsets) < max(start_a, start_b)
                    or end + max(offsets) > min(end_a, end_b) or elapsed < 1_000_000):
                raise ValueError(f"uncovered interval {trace}")
            slow += 1
            low_cpu += 10 * (owner + receiver) < elapsed
            if elapsed < 5_000_000:
                continue
            extreme += 1
            for shift in offsets:
                lo, hi = start + shift, end + shift
                counts[shift] += any(
                    2 * (min(hi, y, v) - max(lo, x, u)) >= elapsed
                    for x, y in gaps_a if y > lo and x < hi for u, v in gaps_b)
    print("slow", slow, "low_cpu", low_cpu, "extreme", extreme, "overlaps", counts)


if __name__ == "__main__":
    if len(sys.argv) < 4 or len(sys.argv) % 3 != 1:
        sys.exit("usage: offline_wake_overlap.py TRACE A B [TRACE A B ...]")
    analyze(list(map(Path, sys.argv[1:])))
