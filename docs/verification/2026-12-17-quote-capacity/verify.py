"""Check the two memory budgets and summarize paired simulated measurements."""
import csv
from itertools import product
from pathlib import Path
from statistics import median

ROOT = Path(__file__).resolve().parent
WINDOWS = (256, 8192, 14336)
STAGES = ("route", "receive_and_record", "apply", "round_trip")
MODES = ("pooled", "bounded")
HOSTS = ("A", "B", "Mac")
TRIALS = range(1, 7)


def verify():
    if not __debug__:
        raise RuntimeError("Run with Python assertions enabled")
    values = {}
    allocated = {host: set() for host in HOSTS}
    with (ROOT / "measurements.csv").open() as stream:
        for row in csv.DictReader(stream):
            host, trial = row["host"], int(row["trial"])
            mode, prior, stage = row["mode"], int(row["prior_orders"]), row["stage"]
            key = host, mode, trial, prior, stage
            assert key not in values and int(row["samples"]) == 2048
            order = MODES if trial % 2 else MODES[::-1]
            assert int(row["position"]) == order.index(mode) + 1
            ns = tuple(int(row[q + "_ns"]) for q in ("p50", "p99", "p999", "max"))
            assert sorted(ns) == list(ns) and min(ns) > 0
            assert 0 < float(row["mean_ns"]) <= ns[-1]
            assert float(row["completed_per_wall_second"]) > 0
            values[key] = ns
            allocated[host].add(int(row["setup_new_bytes"]))
    assert set(values) == set(product(HOSTS, MODES, TRIALS, WINDOWS, STAGES))
    for host in HOSTS:
        assert len(allocated[host]) == 1 and min(allocated[host]) >= 56_000_000
        print(host, "setup bytes", min(allocated[host]))
        for mode, stage in product(MODES, ("round_trip", "route")):
            results = []
            for n in WINDOWS:
                samples = [values[host, mode, i, n, stage] for i in TRIALS]
                results.append(tuple(map(median, zip(*samples))))
            print(mode, stage, "p50/p99/p99.9/max ns", *results)
    start, strategies, maximum = 100_000_000_000, 100, 9_000_000_000
    assert start + (maximum - 1) * strategies + 99 == 999_999_999_999
    assert start + maximum * strategies > 999_999_999_999
    print("history bytes", 56 * maximum, "->", 56 * 1_000_000)


if __name__ == "__main__":
    verify()
