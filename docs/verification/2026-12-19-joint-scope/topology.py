"""Audit a complete two-duration offline capture. Never override the runner's verdict."""
import argparse
from bisect import bisect_left
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path

FIELDS = ("process_requests", "process_ipc_bytes", "quorum_transactions",
          "archive_compare_bytes", "active_ready_reads", "durable_syncs", "witness_syncs")
STEPS = {"witness": 1, "process": 2, "quorum": 3, "tiered": 3}


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def trial(path, info):
    seconds = info["duration_seconds"]
    mode = info["history_format"].removeprefix("packed-varied-")
    layers = ["worker", "storage_process", "quorum"][:STEPS[mode]]
    profile = info["storage_profile"]
    require(info["initial_history_pairs"] == 41527 and info["packed_bytes_per_copy"] == 3987010
            and info["active_segment_frames"] == 4096 and info["archive_segment_frames"] == 83054
            and info["offered_rate_pairs_per_second"] == 20 and not info["working_tree_status"]
            and info["build_type"] == "Release", "unexpected input or build")
    require(profile["steps"] == layers and profile["active_wal_payload_copies"] == 1
            and profile["packed_archive_copies"] == 2
            and profile["independent_host_recovery_verified"] is False, "unexpected storage profile")
    file = path / f"persistent-soak-{seconds}s-20pps.jsonl"
    require(file.name == Path(info["raw_samples"]).name, "unexpected trial name")
    digest = sha256()
    groups = Counter()
    times = []
    totals = Counter()
    with file.open("rb") as fh:
        for line in fh:
            digest.update(line)
            row = json.loads(line)
            if row["type"] in {"rss_sample", "steady_start"}:
                continue
            i = len(times) + 1
            require(row["type"] == "sample" and row["completed_pairs"] == i, "out of order pair")
            require(row["active_segment_frames"] == 4096 and row["archive_segment_frames"] == 83054
                    and row["packed_history_bytes"] == 3987010 and row["varied_history"] is True,
                    "unexpected history")
            if "completed_ns" in row:
                require(row["completed_ns"] // 1_000_000 == row["elapsed_ms"], "inconsistent clock")
            times.append(row["elapsed_ms"])
            rotate = row["manifest_commits"]
            require(rotate == int(i > 1 and (i - 1) % 2048 == 0), "unexpected rotation")
            values = tuple(row["gro2_" + field] for field in FIELDS)
            ipc, size, quorum, compare, reads, syncs, witness = values
            require(all(type(n) is int and n >= 0 for n in values)
                    and (ipc > 0) == (len(layers) >= 2) and (size > 0) == (ipc > 0)
                    and (quorum > 0) == (len(layers) == 3) and reads > 0
                    and (compare > 0) == (mode != "tiered")
                    and syncs == 2 and witness == 2 + rotate, "unexpected work in pair " + str(i))
            groups[("first" if i == 1 else "rotate" if rotate else "regular", values)] += 1
            for key in (*FIELDS, "audit_runs", "audit_payload_bytes"):
                totals[key] += row["gro2_" + key]
    for key, value in totals.items():
        summary = {"archive_compare_bytes": "archive_compare_bytes_total",
                   "durable_syncs": "gro2_successful_durable_syncs_total"}.get(key, "gro2_" + key + "_total")
        require(value == info[summary], "inconsistent total " + key)
    require(len(times) == info["expected_and_completed_pairs"] == 20 * seconds
            and times == sorted(times) and times[0] >= 0, "incomplete trial")
    delivered = bisect_left(times, seconds * 1000)
    minimum = min(bisect_left(times, t + 1000) - bisect_left(times, t)
                  for t in range(seconds * 1000 - 999))
    require(delivered == info["completed_in_offer_window"] and minimum == info["rolling_min_1s"],
            "completion or rolling count mismatch")
    print(file.name, mode, f"on_time={delivered}/{len(times)} min={minimum}",
          f"audits={totals['audit_runs']} bytes={totals['audit_payload_bytes']}",
          "sha256=" + digest.hexdigest())
    for (name, values), count in groups.items():
        print(f"  {name} x{count}", *values)
    return info["source_revision"], info["binary_sha256"], digest.digest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folders", type=Path, nargs="+", help="report directories from the same build")
    args = parser.parse_args()
    identity = None
    inputs = sha256()
    print("per pair:", *FIELDS)
    for path in args.folders:
        print(path.name)
        report = json.loads((path / "persistent-soak-report.json").read_text(encoding="utf8"))
        require(report["require_on_time"] is True and report["require_rolling_pps"] == 20,
                "missing original thresholds")
        durations = [t["duration_seconds"] for t in report["trials"]]
        require(durations in ([2, 5], [30, 300]), "unexpected durations")
        require(len({t["history_format"] for t in report["trials"]}) == 1, "mixed modes")
        for info in report["trials"]:
            revision, binary, digest = trial(path, info)
            inputs.update(digest)
            current = revision, binary, durations
            if identity is None:
                identity = current
                print("source, binary, durations:", *identity)
            require(current == identity, "mixed revisions, builds, or durations")
    print("ordered raw hashes:", inputs.hexdigest())


if __name__ == "__main__":
    main()
