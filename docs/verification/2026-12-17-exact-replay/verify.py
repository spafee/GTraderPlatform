"""Check archived simulated results independently of the takeover program."""
import csv
import json
from collections import Counter
from itertools import product
from pathlib import Path
from statistics import median

ROOT = Path(__file__).resolve().parent
SUCCESS = {"partial", "filled", "cancelled", "duplicate", "odd_proved",
           "odd_full", "odd_partial", "odd_last_split"}
MISSING = {"no_directory", "no_plan", "stripped_plan", "no_receipt", "damaged_receipt",
           "wrong_revision", "wrong_assignment", "wrong_parent_count", "missing_cancel",
           "lost_trade", "odd_stale_cut", "odd_other_plan"}
MISMATCH = {"mislinked", "wrong_route", "odd_no_proof", "odd_missing", "odd_changed",
            "odd_duplicate", "odd_foreign", "odd_full_ambiguous", "odd_partial_ambiguous"}


def enumerate_splits():
    # Count allocations independently. The two parent caps are per order.
    totals = Counter()
    tried = 0
    for a, b in product(range(1, 4), repeat=2):
        total = a + b
        for p in range(1, total):
            for q in range(1, total-p+1):
                for s, pin in product(range(total-p-q+1), range(p+2)):
                    sizes = p, q, s
                    count = 0
                    for parts in product(*(range(n+1) for n in sizes)):
                        tried += 1
                        if pin <= p and parts[0] != pin:
                            continue
                        if sum(parts) > a or sum(sizes)-sum(parts) > b:
                            continue
                        if all(n*a % total or n*a == x*total for n, x in zip(sizes, parts)):
                            count += 1
                    totals[min(count, 2)] += 1
    assert tried == 4946 and totals == {0: 74, 1: 130, 2: 220}
    print("4946 assignments over 424 inputs, 74 infeasible, 130 unique, 220 ambiguous")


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
        retained = sorted(r["retained"])
        if case not in SUCCESS:
            reason = "INCOMPLETE" if case in MISSING else "MISMATCH"
            assert r == dict(case=case, direction=d, trial=trial, reason=reason, retained=r["retained"])
            continue
        assert r["query_only"] is True and "reason" not in r
        other = "100000000004" if dense else "100000000258"
        assert r.pop("orders") == {"100000000001": [7001, 2, 7002, 2], other: [7001, 4]}
        first = [[7001, 1, 7002, 1]]
        if case == "filled":
            first *= 2
        if case == "odd_proved":
            first = [[7002, 1], [7001, 1]]
            assert retained == ["T1", "T2"]
        elif case == "odd_last_split":
            first = [[7002, 1], [7001, 2, 7002, 1]]
            assert retained == ["T1"]
        elif case in ("odd_full", "odd_partial"):
            first = [[7002, 1], [7001, 1], [7002, 1]]
            if case == "odd_full":
                first.append([7001, 1])
            assert retained == ["T1", "T3"]
        else:
            assert not retained
        trades = first + [[7001, 1], [7001, 1]]
        assert r["trades"] == {"T" + str(i+1): t for i, t in enumerate(trades)}
        assert r["replayed"] == len(trades) + (case in ("duplicate", "odd_full"))
        fills = Counter()
        for t in trades:
            for parent, lots in zip(t[::2], t[1::2]):
                fills[parent] += lots
        held_a = int(case not in {"filled", "cancelled", "odd_full", "odd_last_split"})
        held_b = int(held_a and case != "odd_partial")
        assert set(r["parents"]) == {"7001", "7002"}
        for parent, prefix, working in ((7001, [11, 101, 4, 8], 2+held_a),
                                        (7002, [17, 202, 9, 3], held_b)):
            assert r["parents"][str(parent)] == prefix + [
                fills[parent], working, prefix[-1]-fills[parent]-working]
        assert sum(fills.values()) == r["position"] and r["held"] == 2+held_a+held_b
    assert not expected
    assert sum(len(r.get("trades", {})) for r in rows.values()) == 320
    assert sum(r.get("replayed", 0) for r in rows.values()) == 340
    assert sum(len(r["retained"]) for r in rows.values() if r["case"] in SUCCESS) == 70
    assert sum(len(r["trades"])-2 for r in rows.values()
               if r["case"] in SUCCESS and r["case"].startswith("odd_")) == 110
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
    base = ROOT.parent / "2026-12-17-parent-allocation" / machine
    before = set()
    for trial in (1, 2, 3):
        with (base / f"{mode}-{trial}.csv").open() as stream:
            before.update(int(row["setup_new_bytes"]) for row in csv.DictReader(stream))
    assert len(before) == 1 and before.pop() - next(iter(setup)) == 176_000_000
    print(machine, mode, "setup", setup.pop())
    for stage in stages:
        medians = [tuple(map(median, zip(*values[n, stage]))) for n in windows]
        print(" ", stage, *medians)


def recovery(machine):
    with (ROOT / machine / "cold.csv").open() as stream:
        timings = []
        for row in list(csv.reader(stream))[1:]:
            nums = list(map(int, row))
            assert nums[:-1] == [16384, 16385, 32768, 16384, 16384, 0, 0, 2604, 180, 2900]
            timings.append(nums[-1])
    assert len(timings) == 5 and min(timings) > 0
    print(machine, "cold us", min(timings), median(timings), max(timings))


def compare(machine):
    stages = ("route", "receive_and_record", "apply", "round_trip")
    windows = (256, 8192, 14336)
    expected = []
    for pair in range(1, 7):
        sequence = ("before", "after") if pair % 2 else ("after", "before")
        expected.extend(product([pair], sequence, windows, stages))
    samples = {}
    with (ROOT / machine / "paired.csv").open() as stream:
        for row in csv.DictReader(stream):
            revision = row["revision"]
            key = int(row["pair"]), revision, int(row["prior_orders"]), row["stage"]
            assert key not in samples and int(row["samples"]) == 2048
            setup = 345646128 if machine == "mac" else 345646105
            assert int(row["setup_new_bytes"]) == setup - 176000000*(revision == "after")
            ns = tuple(int(row[k+"_ns"]) for k in ("p50", "p99", "p999", "max"))
            assert sorted(ns) == list(ns) and min(ns) > 0
            samples[key] = ns
    assert list(samples) == expected
    for n, stage in product(windows, stages):
        summary = []
        for rev in ("before", "after"):
            values = [samples[i, rev, n, stage] for i in range(1, 7)]
            summary.append(tuple(map(median, zip(*values))))
        print(machine, "paired", n, stage, *summary)


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("run without -O")
    enumerate_splits()
    baseline = replay(False)
    assert baseline == replay(True)
    print("244 cases, 160 read-only, 48 incomplete, 36 mismatched")
    for host in ("mac", "A", "B"):
        recovery(host)
        compare(host)
        for kind in ("dense", "pooled"):
            benchmark(host, kind)
