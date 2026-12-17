"""Recompute the offline results from raw, host-neutral samples."""
from collections import Counter
import csv
import json
from pathlib import Path
from statistics import median

if not __debug__:
    raise RuntimeError("Run without -O")
root = Path(__file__).resolve().parent
runs = [json.loads(line) for line in (root / "dual.jsonl").read_text().splitlines()]
success = ("filled", "cancelled", "denied")
reasons = dict.fromkeys(("missing", "substitution", "unfenced", "lost_trade",
                         "stale", "pending", "no_denial"), "INCOMPLETE")
reasons.update(cash="MISMATCH", delayed="OLD_BOOK")
expected = [(case, trial) for case in success for trial in range(20)]
expected.extend((case, 0) for case in reasons)
assert len(runs) == 2 * len(expected)
for direction in (0, 1):
    samples = [r for r in runs if r["direction"] == direction]
    assert Counter((r["case"], r["trial"]) for r in samples) == Counter(expected)
    for r in samples:
        case = r["case"]
        late = 1 + r["trial"] % 3
        partial = case in ("cancelled", "pending")
        assert r["executions"] == (2 if partial else 3)
        assert r["issued"] == (1 if case == "missing" else 2)
        assert r["position"] == late + (1 if partial else 4)
        assert r["held"] == 4 - late + (3 if case == "pending" else 0)
        assert r["stopped_us"] > 0
        if case in success:
            assert r["fresh"] == "100000000260" and "reason" not in r
            assert r["final"] == r["position"] + 4
            assert r["facts"] == (8 if case == "filled" else 9)
            assert r["stopped_us"] < r["fresh_us"] < r["ack_us"]
        else:
            assert r["reason"] == reasons[case]
            assert not r.keys() & {"fresh", "final", "fresh_us", "ack_us", "facts"}
    for key in ("fresh_us", "ack_us"):
        values = [r[key] for r in samples if r["case"] in success]
        print(direction, key, len(values), median(values), max(values))


def allocations(platform, version):
    with (root / f"{platform}-{version}.csv").open() as f:
        rows = list(csv.DictReader(f))
    assert len(rows) == 30
    result = {}
    for n in (2, 64, 1024, 8192, 16384):
        for kind in ("full", "numbered"):
            group = [r for r in rows if int(r["orders"]) == n and r["variant"] == kind]
            assert sorted(int(r["trial"]) for r in group) == [1, 2, 3]
            assert all(int(r["position"]) == int(r["working"]) == n // 2 for r in group)
            issuer, = {int(r["issuer_alloc_bytes"]) for r in group}
            restore, = {int(r["restore_alloc_bytes"]) for r in group}
            result[n, kind] = issuer, restore, median(int(r["restore_us"]) for r in group)
    return result


for host in ("macos", "linux-a", "linux-b"):
    old, new = (allocations(host, variant) for variant in ("old", "new"))
    for k in old:
        assert old[k][0] == new[k][0] and 0 < new[k][1] < old[k][1]
        if k[0] == 16384:
            print(host, k[1], old[k][1], new[k][1],
                  "%.2f%%" % (100 * (1 - new[k][1]/old[k][1])), old[k][2], new[k][2])

for host in ("macos", "linux-a", "linux-b"):
    with (root / f"{host}-peak.csv").open() as f:
        rows = list(csv.DictReader(f))
    assert len(rows) == 40
    groups = {}
    for version in ("old", "new"):
        baseline = allocations(host, version)
        if host == "macos" and version == "new":
            earlier = allocations(host, "intermediate")
            assert all(earlier[k][:2] == baseline[k][:2] for k in baseline)
        for kind in ("full", "numbered"):
            peaks = {}
            for r in rows:
                if (r["mode"], r["version"]) != (kind, version):
                    continue
                assert int(r["orders"]) == 16384
                assert (int(r["issuer_alloc_bytes"]), int(r["restore_alloc_bytes"])) == \
                    baseline[16384, kind][:2]
                before, after, end = [int(r[k+"_peak_bytes"]) for k in ("before", "restore", "total")]
                assert 0 < before <= after <= end and int(r["restore_us"]) > 0
                trial = int(r["trial"])
                assert trial not in peaks
                peaks[trial] = after
            assert sorted(peaks) == list(range(1, 11))
            groups[version, kind] = peaks
    for kind in ("full", "numbered"):
        a, b = [groups[v, kind] for v in ("old", "new")]
        assert all(b[t] < a[t] for t in a)
        x, y = median(a.values()), median(b.values())
        print(host, kind, "peak MiB %.3f %.3f %.2f%%" % (x/2**20, y/2**20, 100*(1-y/x)))
