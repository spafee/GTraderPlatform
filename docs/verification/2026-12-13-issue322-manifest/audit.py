"""Recompute successful manifest publication statistics from the raw trials."""
import json
from pathlib import Path

root = Path(__file__).parent
phases = ["manifest_" + name + "_ns" for name in
          ("precheck", "encode_write", "fsync", "postcheck")]
binaries = set()
for history in (256, 4096, 32768):
    rows = []
    for repetition in (1, 2):
        folder = root / f"{history}-{repetition}"
        trials = json.loads((folder / "persistent-soak-report.json").read_text())["trials"]
        assert len(trials) == 2
        for seconds, trial in enumerate(trials, 1):
            assert trial["source_revision"] == "be088a76eaf540e5d8a2cac8e4b40c4bb108c1a9"
            binaries.add(trial["binary_sha256"])
            assert trial["initial_history_pairs"] == history and trial["active_segment_frames"] == 4
            raw = folder / f"persistent-soak-{seconds}s-10pps.jsonl"
            records = map(json.loads, raw.read_text().splitlines())
            pairs = [r for r in records if r["type"] == "sample"]
            assert len(pairs) == seconds * 10
            for n, pair in enumerate(pairs, 1):
                assert pair["completed_pairs"] == n
                assert pair["manifest_commits"] == int(n > 1 and n % 2 == 1)
                assert pair["rotations_finished"] == (2*n-1)//4
                assert all(pair[k] >= 0 for k in phases)
                assert sum(pair[k] for k in phases) <= pair["ready_service_ns"] + pair["claim_service_ns"]
            busy = [pair for pair in pairs if pair["manifest_commits"]]
            summary = trial["manifest_publication"]
            assert len(busy) == summary["commits"] == summary["rotating_pairs"]
            for key in phases:
                values = sorted(r[key] for r in busy)
                assert sum(values) == summary[key]["total"]
                for label, p in (("p50", 500), ("p99", 990), ("p99_9", 999)):
                    assert summary[key][label] == values[(len(values)*p-1)//1000]
            rows.extend(busy)
    print(history, len(rows), *[sum(r[key] for r in rows) for key in phases])
assert len(binaries) == 1
