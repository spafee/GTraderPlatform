"""Compare two complete captures without changing either runner's verdict."""
import argparse
from bisect import bisect_left
from hashlib import sha256
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-18-history-watch"))
import compare

audit = compare.audit
BUILDS = {
    audit.SCOPED_FULL: "e4abffb8d1f3e4d23828debc2a93569e36ca5a29baf01fc59a85dc263cd4639f",
    audit.BLOCK_READS: "ab653101635fac5247a49053768cfd96c34911970c9010a4c0787b171a113c22",
}
# Background patrol cadence can vary. Check the foreground counters even on
# the first pair and on the two different rotation boundaries.
COUNTERS = ("archive_compare_bytes", "archive_bytes_read", "bytes_read", "cut_store_bytes_read",
            "process_read_bytes", "witness_checks", "witness_syncs", "durable_syncs",
            "process_requests", "quorum_transactions", "active_ready_reads")
TIMERS = ("archive_validation_ns", "archive_compare_ns", "process_cpu_ns", "quorum_ns")


def collect(folder, label, revision):
    trials = compare.capture(folder, label, revision)
    for trial in trials:
        assert trial["binary"] == BUILDS[revision]
        sec, rate = trial["seconds"], trial["rate"]
        path = folder / label / "soak" / f"persistent-soak-{sec}s-{rate}pps.jsonl"
        raw = path.read_bytes()
        assert sha256(raw).hexdigest() == trial["raw_sha256"]
        rows = [s for s in map(json.loads, raw.splitlines()) if s["type"] == "sample"]
        assert len(rows) == sec * rate
        digest = sha256()
        for row in rows:
            for name in COUNTERS:
                value = row["gro2_" + name]
                assert type(value) is int and value >= 0
                digest.update(value.to_bytes(8, "big"))
        trial["ordered_work_sha256"] = digest.hexdigest()
        trial["mean_ns"] = {k: sum(r["gro2_" + k] for r in rows) / len(rows) for k in TIMERS}
        del trial["samples"]["roundtrip_ns"], trial["samples"]["route_service_ns"]
        del trial["samples"]["processing_ns"]
    return trials


def analyze(folder, revision, section):
    data = {}
    if section != "tiered":
        data["full"] = collect(folder, "full", revision)
    if section != "full":
        data["gate"] = collect(folder, "gate", revision)
        data["saturated"] = collect(folder, "saturated", revision)
        for paced, busy in zip(data["gate"], data["saturated"], strict=True):
            arrivals = paced["samples"]["completed_ns"]
            loaded = busy["samples"]["completed_ns"]
            diag = audit.soak.tiered_diagnostics(paced["seconds"], arrivals, loaded)
            # Independently enumerate all complete seconds of uninterrupted
            # busy time, including the drain after the last scheduled offer.
            if busy["stats"]["longest_overdue"] == len(loaded) - 1:
                ms = [value // 1_000_000 for value in loaded]
                assert diag["capacity_min_1s"] == min(
                    bisect_left(ms, i+1000) - bisect_left(ms, i) for i in range(ms[-1]-999))
            else:
                assert diag["capacity_min_1s"] is None
            assert diag["response_p99_ns"] == paced["stats"]["quantiles_ns"]["schedule_to_finish"][1]
            assert diag["outstanding_at_deadline"] == len(arrivals) - paced["stats"]["completed_in_offer_window"]
            paced["diagnostics"] = diag
    for trials in data.values():
        for trial in trials:
            del trial["samples"]
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("--section", choices=("full", "tiered", "all"), default="all")
    args = parser.parse_args()
    if not __debug__:
        parser.error("keep assertions enabled")
    results = {}
    for host in ("runA", "runB"):
        old = analyze(args.before / host, audit.SCOPED_FULL, args.section)
        new = analyze(args.after / host, audit.BLOCK_READS, args.section)
        for label, trials in new.items():
            compare.check_work(old[label], trials)
            for a, b in zip(old[label], trials, strict=True):
                assert a["ordered_work_sha256"] == b["ordered_work_sha256"], (host, label, b["seconds"])
        results[host] = dict(before=old, after=new)
    print(json.dumps(results, indent=2))


if __name__ == "__main__":
    main()
