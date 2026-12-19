"""Check archived simulated results independently of the takeover program."""
import csv
import json
from collections import Counter
from itertools import product
from pathlib import Path
from statistics import median

ROOT = Path(__file__).resolve().parent
SUCCESS = {"partial", "filled", "cancelled", "duplicate", "odd_proved"}
MISSING = {"no_directory", "no_plan", "stripped_plan", "no_receipt", "damaged_receipt",
           "wrong_revision", "wrong_assignment", "wrong_parent_count", "missing_cancel",
           "lost_trade", "odd_stale_cut", "odd_other_plan"}
MISMATCH = {"mislinked", "wrong_route", "odd_no_proof", "odd_missing", "odd_changed",
            "odd_duplicate", "odd_foreign"}


def replay(dense):
    name = "dense" if dense else "wide"
    expected = {(direction, case, trial) for direction in (0, 1)
                for case in SUCCESS | MISSING | MISMATCH
                for trial in range(5 if case in SUCCESS else 1)}
    rows = {}
    for line in (ROOT / (name + ".jsonl")).read_text().splitlines():
        r = json.loads(line)
        d, case, trial = r["direction"], r["case"], r["trial"]
        key = d, case, trial
        assert key in expected and r.pop("dense") is dense
        expected.remove(key)
        rows[key] = r
        if case not in SUCCESS:
            reason = "INCOMPLETE" if case in MISSING else "MISMATCH"
            assert r == dict(case=case, direction=d, trial=trial, reason=reason)
            continue
        assert r["query_only"] is True and "reason" not in r
        other = "100000000004" if dense else "100000000258"
        assert r.pop("orders") == {"100000000001": [7001, 2, 7002, 2], other: [7001, 4]}
        first = [[7001, 1, 7002, 1]]
        if case == "filled":
            first *= 2
        if case == "odd_proved":
            first = [[7002, 1], [7001, 1]]
        trades = first + [[7001, 1], [7001, 1]]
        assert r["trades"] == {"T" + str(i+1): t for i, t in enumerate(trades)}
        assert r["replayed"] == len(trades) + (case == "duplicate")
        fills = Counter()
        for t in trades:
            for parent, lots in zip(t[::2], t[1::2]):
                fills[parent] += lots
        residual = int(case not in {"filled", "cancelled"})
        assert set(r["parents"]) == {"7001", "7002"}
        for parent, prefix, working in ((7001, [11, 101, 4, 8], 2+residual),
                                        (7002, [17, 202, 9, 3], residual)):
            assert r["parents"][str(parent)] == prefix + [
                fills[parent], working, prefix[-1]-fills[parent]-working]
        assert sum(fills.values()) == r["position"] and r["held"] == 2+residual*2
    assert not expected
    assert sum(len(r.get("trades", {})) for r in rows.values()) == 170
    assert sum(r.get("replayed", 0) for r in rows.values()) == 180
    return rows


def benchmark(machine, mode):
    windows = (256, 8192, 14336)
    stages = ("route", "receive_and_record", "apply", "round_trip")
    values = {key: [] for key in product(windows, stages)}
    setup = set()
    for trial in (1, 2, 3):
        pending = set(values)
        with (ROOT / machine / f"{mode}-{trial}.csv").open() as stream:
            for row in csv.DictReader(stream):
                key = int(row["prior_orders"]), row["stage"]
                pending.remove(key)
                assert int(row["samples"]) == 2048
                latencies = [int(row[k+"_ns"]) for k in ("p50", "p99", "p999", "max")]
                assert sorted(latencies) == latencies and min(latencies) > 0
                values[key].append(latencies)
                setup.add(int(row["setup_new_bytes"]))
        assert not pending
    assert len(setup) == 1
    print(machine, mode, "setup", setup.pop())
    for stage in stages:
        medians = [tuple(map(median, zip(*values[n, stage]))) for n in windows]
        print(" ", stage, *medians)


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("run without -O")
    baseline = replay(False)
    assert baseline == replay(True)
    print("176 cases, 100 read-only, 48 incomplete, 28 mismatched")
    for host in ("mac", "A", "B"):
        with (ROOT / host / "cold.csv").open() as stream:
            timings = []
            for row in list(csv.reader(stream))[1:]:
                numbers = list(map(int, row))
                assert numbers[:-1] == [16384, 16385, 32768, 16384, 16384, 0, 0, 2604, 180, 2900]
                timings.append(numbers[-1])
            assert len(timings) == 5 and min(timings) > 0
            print(host, "cold us", min(timings), median(timings), max(timings))
        for kind in ("dense", "pooled"):
            benchmark(host, kind)
