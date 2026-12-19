"""Recompute the local witnessed GRO2 runs from selected per-pair columns."""
from bisect import bisect_left
import csv
import gzip
from pathlib import Path

ROOT = Path(__file__).resolve().parent
RATE = 20
COLUMNS = """completed_pairs scheduled_ns started_ns completed_ns
ready_service_ns claim_service_ns ready_fsync_ns claim_fsync_ns
gro2_archive_validation_ns gro2_pread_calls gro2_bytes_read gro2_archive_bytes_read
gro2_archive_compare_bytes gro2_cut_store_bytes_read gro2_witness_bytes_read
gro2_witness_checks gro2_witness_syncs gro2_durable_syncs gro2_frame_bytes
gro2_bytes_written request_depth completion_depth unresolved rotations_finished""".split()
IDENTICAL = COLUMNS[10:20] + ["rotations_finished"]


def check(ok, detail):
    if not ok:
        raise ValueError(detail)


def metrics(rows, seconds):
    check(len(rows) == RATE * seconds, "incomplete trial")
    stamps, services, previous = [], [], 0
    for i, row in enumerate(rows):
        end = row["completed_ns"]
        check(row["completed_pairs"] == i + 1 and
              row["scheduled_ns"] == i*1_000_000_000//RATE and
              max(previous, row["scheduled_ns"]) <= row["started_ns"] <= end,
              ("timing", i+1))
        check(row["gro2_durable_syncs"] == 2 and row["gro2_frame_bytes"] == 404
              and row["gro2_bytes_written"] == 808 and row["gro2_witness_syncs"] >= 2
              and row["gro2_archive_compare_bytes"] > 0 and not row["unresolved"],
              ("coverage", i+1))
        stamps.append(end//1_000_000)
        services.append(row["ready_service_ns"] + row["claim_service_ns"])
        previous = end
    services.sort()
    windows = [bisect_left(stamps, i+1000) - bisect_left(stamps, i)
               for i in range(seconds*1000-999)]
    # At a fixed 50 ms cadence, losing a completion at t + 1 ms means
    # its twentieth successor must finish by t + 1000 ms, inclusive.
    last_start = seconds * 1000 - 1000
    late_successors = sum(end - start > 1000
                          for start, end in zip(stamps, stamps[RATE:])
                          if start < last_start)
    check((min(windows) >= RATE) == (stamps[RATE - 1] < 1000 and
                                     not late_successors), "window boundary")
    return dict(on_time=bisect_left(stamps, seconds*1000), minimum=min(windows),
                deficient=sum(n < RATE for n in windows),
                peak_lag_ms=max(t-i*1000//RATE for i,t in enumerate(stamps)),
                queue_peak=max(r["request_depth"]+r["completion_depth"] for r in rows),
                p50=services[(len(rows)*500+999)//1000-1],
                p99=services[(len(rows)*990+999)//1000-1],
                p999=services[(len(rows)*999+999)//1000-1],
                calls=sum(r["gro2_pread_calls"] for r in rows),
                archive_ns=sum(r["gro2_archive_validation_ns"] for r in rows),
                fsync_ns=sum(r["ready_fsync_ns"]+r["claim_fsync_ns"] for r in rows),
                read_bytes=sum(r["gro2_bytes_read"] for r in rows),
                archive_bytes=sum(r["gro2_archive_bytes_read"] for r in rows),
                worst_start_ms=windows.index(min(windows)),
                late_successors=late_successors)


def main():
    with gzip.open(ROOT / "pairs.csv.gz", "rt", newline="") as f:
        pairs = csv.DictReader(f)
        check(pairs.fieldnames == ["run"] + COLUMNS, "column mismatch")
        with (ROOT / "results.csv").open(newline="") as table:
            results = list(csv.DictReader(table))
        expected = [f"{name}{n}-{history}-{side}-{seconds}"
                    for name, histories, durations in (
                        ("small", [256,4096,32768,41527], [2,5]), ("full",[41527],[30,300]))
                    for n in (1,2) for history in histories for seconds in durations
                    for side in "ABC"]
        check([r["run"] for r in results] == expected, "unexpected inventory")
        builds = {}
        for entry in results:
            name = entry["run"]
            _, _, side, seconds = name.split("-")
            build = entry["commit"], entry["binary"]
            check(builds.setdefault(side, build) == build, ("mixed builds", side))
            rows = []
            for _ in range(int(seconds)*RATE):
                row = next(pairs)
                check(row.pop("run") == name, "unexpected row order")
                rows.append({k:int(v) for k,v in row.items()})
            actual = metrics(rows, int(seconds))
            for k, v in actual.items():
                check(v == int(entry[k]), (name, k, v, entry[k]))
            if side == "A":
                baseline = rows
            else:
                for i, (left, right) in enumerate(zip(baseline, rows)):
                    for k in IDENTICAL:
                        check(left[k] == right[k], (name, i+1, k))
            if side == "B":
                worker_calls = [r["gro2_pread_calls"] for r in rows]
            elif side == "C":
                check(worker_calls == [r["gro2_pread_calls"] for r in rows],
                      (name, "worker read counts"))
            print(name, actual["on_time"], actual["minimum"], actual["calls"])
        check(len({v[0] for v in builds.values()}) == 3 and
              len({v[1] for v in builds.values()}) == 3, "expected three builds")
        check(next(pairs, None) is None, "extra samples")


if __name__ == "__main__":
    main()
