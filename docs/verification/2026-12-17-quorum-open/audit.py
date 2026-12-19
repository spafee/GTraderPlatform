"""Audit the saved packing comparison and original 4096-frame acceptance trials."""
from pathlib import Path
import argparse
import hashlib
import json
import statistics
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "2026-12-17-active-storage"))
import verify as checks

sys.path.insert(0, str(HERE.parents[2] / "tools"))
import gro2_persistent_soak as soak

REVISION = "5d28b891b1d0ce62e0f799f22a228070293ab2f5"
DIGEST = "62507acd216362fde056f83aa31273b2e491288dddb9e4fb673f49d2cf611bcf"


def packing(folder):
    digests = {name: value for value, name in
               (line.split() for line in (folder / "pack.sha256").read_text().splitlines())}
    assert digests["before.packed"] == digests["after.packed"] == DIGEST
    assert digests["pack_probe.cpp"] == hashlib.sha256((HERE / "pack_probe.cpp").read_bytes()).hexdigest()
    data = {}
    for mode in ("before", "after"):
        rounds = []
        for trial in range(1, 7):
            raw = (folder / f"pack-{trial}-{mode}.jsonl").read_text()
            values = [json.loads(line) for line in raw.splitlines()]
            assert [r["round"] for r in values] == [1, 2, 3]
            for r in values:
                assert (r["pairs"], r["logical_bytes"], r["packed_bytes"]) == (41527, 33553816, 3987010)
                assert (r["logical_crc32"], r["packed_crc32"]) == (461736488, 3758338859)
            rounds.append([[r["wall_ns"], r["cpu_ns"]] for r in values])
        data[mode] = rounds
    return dict(digests=digests, rounds=data)


def gates(folder):
    report = json.loads((folder / "persistent-soak-report.json").read_text())
    binary = report["trials"][0]["binary_sha256"]
    trials = checks.from_raw(folder, REVISION, binary, 41527, [30, 300], prefix_revision=REVISION)
    clocks = []
    for t in report["trials"]:
        assert not t["working_tree_status"]
        with (folder / Path(t["raw_samples"]).name).open() as stream:
            rows = [x for x in map(json.loads, stream) if x["type"] == "sample"]
        clock = soak.serial_clock_summary(rows, 20)
        assert clock and clock == t["serial_driver_clock"]
        clocks.append(clock)
    return dict(revision=REVISION, binary_sha256=binary, history=41527, trials=trials, clocks=clocks)


def summarize(data):
    assert set(data["packing"]) == {"linux", "mac"}
    for host, test in data["packing"].items():
        assert test["digests"]["before.packed"] == test["digests"]["after.packed"] == DIGEST
        assert test["digests"]["pack_probe.cpp"] == hashlib.sha256((HERE / "pack_probe.cpp").read_bytes()).hexdigest()
        for column, kind in enumerate(("wall", "CPU")):
            a, b = [[statistics.median(r[column] for r in batch) for batch in test["rounds"][mode]]
                    for mode in ("before", "after")]
            assert len(a) == len(b) == 6 and min(a + b) > 0
            print(host, kind, "ms", *(round(statistics.median(x)/1e6, 3) for x in (a, b)),
                  "faster rounds", sum(x < y for x, y in zip(b, a)))
    for host, test in data["gates"].items():
        assert test["revision"] == REVISION and test["history"] == 41527
        assert [x["seconds"] for x in test["trials"]] == [30, 300] and len(test["clocks"]) == 2
        for t, c in zip(test["trials"], test["clocks"]):
            n = 20 * t["seconds"]
            rotations = (n - 1) // 2048
            totals = t["totals"]
            assert totals["quorum_transactions"] == n*18 + 2 + 8*rotations
            assert totals["process_requests"] == n*14 + 2 + 6*rotations
            assert totals["durable_syncs"] == 2*n
            assert totals["witness_syncs"] == 2*n + rotations
            print(host, n, "due", c["already_due"], "processing p99 ms", c["processing"]["p99_ns"]/1e6)
    checks.verify(data["gates"], None, prefix_revision=REVISION)


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Enable assertions")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--raw", type=Path)
    parser.add_argument("--capture", action="store_true")
    args = parser.parse_args()
    if args.capture and not args.raw:
        parser.error("Capture requires original measurements")
    if args.raw:
        data = dict(packing={h: packing(args.raw / h) for h in ("mac", "linux")},
                    gates={h: gates(args.raw / h / "gate") for h in ("linux", "mac")
                           if (args.raw / h / "gate").is_dir()})
        assert "linux" in data["gates"]
        if args.capture:
            (HERE / "samples.json").write_text(checks.format_samples(data) + "\n")
        else:
            assert data == json.loads((HERE / "samples.json").read_text())
    else:
        data = json.loads((HERE / "samples.json").read_text())
    summarize(data)
