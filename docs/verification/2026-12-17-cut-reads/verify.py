"""Compare the pre-write cut reads with the previous full-history measurements."""
import argparse
import importlib.util
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parent
BASE = ROOT.parent / '2026-12-17-prefix-reads'
REVISION = '3e73889c52f0f49bf0013b58a112890228b839a8'
spec = importlib.util.spec_from_file_location(
    "active_checks", ROOT.parent / '2026-12-17-active-storage' / 'verify.py')
checks = importlib.util.module_from_spec(spec)
spec.loader.exec_module(checks)
HOSTS = ("mac", "linux")


def check_counts(t, candidate):
    # Model the file sizes before the Ready and Unknown appends directly.
    count = 20 * t["seconds"]
    rotations = (count - 1) // 2048
    old = [120 * (2 * (i % 2048) + 1) for i in range(count)]
    avoided = sum(b + (b + 120) for b in old)
    prior = sum(8880 * (i % 2048 + 1) + 840 for i in range(count))
    prior += 240 + 14259960 * rotations
    totals = t["totals"]
    assert totals["cut_store_bytes_read"] == prior - (avoided if candidate else 0)
    assert totals["process_requests"] == 14 * count + 2 + 6 * rotations
    assert totals["quorum_transactions"] == 18 * count + 2 + 8 * rotations
    assert t["depth"] == 0
    return avoided


def main():
    if not __debug__:
        raise RuntimeError("Run with Python assertions enabled")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("raw", nargs="?", type=Path, help="folder containing mac/ and linux/")
    parser.add_argument("--capture", action="store_true")
    args = parser.parse_args()
    if args.capture:
        if not args.raw:
            parser.error("capture requires two raw runs")
        data = {}
        for label in HOSTS:
            folder = args.raw / label
            report = json.loads((folder / "persistent-soak-report.json").read_text())
            binary = report["trials"][0]["binary_sha256"]
            assert all(not t["working_tree_status"] for t in report["trials"])
            trials = checks.from_raw(folder, REVISION, binary, 41527, [30, 300],
                                     prefix_revision=REVISION)
            data[label] = dict(revision=REVISION, binary_sha256=binary,
                               history=41527, trials=trials)
            for t in trials:
                check_counts(t, True)
        print(checks.format_samples(data))
        return
    prior = json.loads((BASE / "samples.json").read_text())
    previous = {label: prior[label] for label in HOSTS}
    data = json.loads((ROOT / "samples.json").read_text())
    assert set(data) == set(HOSTS)
    for label in HOSTS:
        for group, revision in [(previous, '2e474ad7c348147cf68ede1c1e2edce8cad8f508'),
                                (data, REVISION)]:
            case = group[label]
            assert case["history"] == 41527 and case["revision"] == revision
            assert re.fullmatch("[0-9a-f]{64}", case["binary_sha256"])
            assert [t["seconds"] for t in case["trials"]] == [30, 300]
            for t in case["trials"]:
                avoided = check_counts(t, group is data)
                if group is data:
                    print(label, t["seconds"], "old cut bytes avoided", avoided)
    first = json.loads((ROOT / "initial.json").read_text())
    first_revision = '1d37475acf19a7088ebd27d789a73804ab158358'
    assert set(first) == {"initial"}
    assert first["initial"]["revision"] == first_revision
    assert first["initial"]["history"] == 41527
    assert [t["seconds"] for t in first["initial"]["trials"]] == [30, 300]
    for trial in first["initial"]["trials"]:
        check_counts(trial, True)
    checks.verify(first, args.raw, prefix_revision=first_revision)
    checks.verify(previous, None, label_prefix="previous-")
    checks.verify(data, args.raw, prefix_revision=REVISION, label_prefix="candidate-")


if __name__ == "__main__":
    main()
