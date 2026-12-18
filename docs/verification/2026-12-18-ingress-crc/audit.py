"""Audit G2W5 and G2W4 with the same 20/s gate. The 100/s run is diagnostic."""
from bisect import bisect_left, bisect_right
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import re
from statistics import median
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "2026-12-17-cut-reads"))
from timing import checks, missed_windows, quantiles, soak

REVISION = "16db4e9d6d029bff19bbaa19617a39b51c2c90a0"
SCOPED_FULL = "9fcfda1001839c9b118a6d62da695c4fc1d322a3"
BLOCK_READS = "cb9482d06482c97c4806388d7b909de772e27b42"
RUNS = {"gate": (20, [30, 300]), "saturated": (100, [6, 60]), "full": (20, [30, 300])}
RANGES = [(1, 256), (2049, 2304), (4097, 4352), (5889, 6000)]


def calculate(samples, rate, seconds):
    """Rebuild windows and contiguous overdue spans using the original serial clock."""
    end = samples["completed_ns"]
    processing = samples["processing_ns"]
    trip = samples["roundtrip_ns"]
    service = samples["route_service_ns"]
    n = seconds * rate
    for values in (end, processing, trip, service):
        assert len(values) == n and all(type(v) is int and v > 0 for v in values)
    stamps = [e // 1_000_000 for e in end]
    due = [i * 1_000_000_000 // rate for i in range(n)]
    lag = [e - t for e, t in zip(end, due)]
    longest = run = last = overdue = 0
    previous_work, dispatch = [], []
    for i in range(n):
        previous = end[i-1] if i else 0
        assert end[i] - processing[i] >= max(previous, due[i])
        assert max(trip[i], service[i]) <= processing[i]
        previous_work.append(max(0, previous - due[i]))
        dispatch.append(end[i] - processing[i] - max(previous, due[i]))
        assert previous_work[-1] + dispatch[-1] + processing[i] == lag[i]
        run = run + 1 if previous > due[i] else 0
        overdue += int(run > 0)
        if run > longest:
            longest, last = run, i
    busy = end[last] - end[last - longest]

    # Directly enumerate every integer start. The driver uses an edge sweep.
    counts = [bisect_left(stamps, i + 1000) - bisect_left(stamps, i)
              for i in range(seconds * 1000 - 999)]
    windows = soak.completion_windows(stamps, seconds, 20)
    deficit = windows["rolling_deficit"]
    gaps = Counter(str(max(0, 20 - count)) for count in counts)
    assert len(counts) == deficit["total_windows"]
    assert gaps == deficit["windows_by_deficit"]
    assert sum(int(k) * v for k, v in gaps.items()) == deficit["missing_pair_windows"]
    assert len(counts) - gaps["0"] == deficit["windows_below_target"]
    assert (min(counts), counts.index(min(counts))) == (
        windows["rolling_min_1s"], windows["rolling_min_1s_start_ms"])
    assert bisect_left(stamps, seconds * 1000) == windows["completed_in_offer_window"]
    rotations = [bool(i and i % 2048 == 0) for i in range(n)]
    misses = missed_windows(stamps, lag, rotations, counts) if rate == 20 else None
    if rate == 20:
        # Exactly 20 scheduled starts in every second. An extra millisecond
        # across a 20-pair interval leaves a gap after the earlier completion.
        exact = stamps[19] < 1000 and all(b <= a+1000 for a, b in zip(stamps, stamps[20:]))
        assert exact == (min(counts) >= 20 and end[-1] < seconds * 1_000_000_000)
    clocks = dict(previous_work=previous_work, dispatch=dispatch,
                  processing=processing, roundtrip=trip, route_service=service,
                  schedule_to_finish=lag,
                  outside_roundtrip=[p - t for p, t in zip(processing, trip)])
    segments = {f"{a}-{b}": {k: median(v[a-1:b]) for k, v in clocks.items()}
                for a, b in RANGES if b <= n}
    # Scheduled releases outstanding just after each completion. The serial
    # driver has no corresponding physical queue of this size.
    due_count = max(bisect_right(due, e) - i - 1 for i, e in enumerate(end))
    return dict(**windows, misses=misses, already_due=overdue, longest_overdue=longest,
                peak_scheduled_outstanding=due_count, last_ns=end[-1],
                overdue_span_ns=busy, overdue_pairs_per_sec=longest * 1e9 / busy if busy else None,
                quantiles_ns={k: quantiles(v) for k, v in clocks.items()}, medians_ns=segments)


def read_run(root, label, revision=REVISION, *, scale=None):
    rate, durations = RUNS[label]
    tiered = label != "full"
    history = 41527
    if scale is not None:
        # Only the dedicated short full-history series varies this input.
        prefix, history = scale
        assert label == "full" and prefix in ("old", "new")
        assert history in (256, 4096, 32768, 41527)
        label, durations = f"{prefix}-{history}", [6, 12]
    folder = root / label / "soak"
    report = json.loads((folder / "persistent-soak-report.json").read_text())
    assert report["require_on_time"] is True and report["require_rolling_pps"] == 20
    assert [t["duration_seconds"] for t in report["trials"]] == durations
    results = []
    for t in report["trials"]:
        sec = t["duration_seconds"]
        assert t["source_revision"] == revision and not t["working_tree_status"]
        assert t["dirty_diff_sha256"] == sha256(b"").hexdigest() and t["build_type"] == "Release"
        assert t["history_format"] == ("packed-varied-tiered" if tiered else "packed-varied-quorum")
        assert t["gro2_tiered_enabled"] is tiered and t["gro2_quorum_enabled"] is True
        assert t["initial_history_pairs"] == history and t["active_segment_frames"] == 4096
        assert t["offered_rate_pairs_per_second"] == rate
        raw = (folder / Path(t["raw_samples"]).name).read_bytes()
        rows = [r for r in map(json.loads, raw.splitlines()) if r["type"] == "sample"]
        assert len(rows) == sec * rate == t["expected_and_completed_pairs"]
        assert soak.serial_clock_summary(rows, rate) == t["serial_driver_clock"]
        assert soak.quorum_phase_summary(rows, True) == t["gro2_quorum_phases"]
        for key, value in soak.process_timing_summary(rows, True, True).items():
            assert t[key] == value
        for i, r in enumerate(rows):
            rotate = int(i > 0 and i % 2048 == 0)
            assert r["offered_pairs"] == r["completed_pairs"] == i + 1
            assert r["rotations_started"] == r["rotations_finished"] == i // 2048
            assert r["manifest_commits"] == rotate and r["active_segment_frames"] == 4096
            assert r["archive_segment_frames"] == history * 2
            assert r["packed_history_bytes"] == t["packed_bytes_per_copy"] > 0
            assert r["logical_route_offset_bytes"] == (history + i + 1) * 808
            assert r["gro2_durable_syncs"] == 2 and r["gro2_write_measurement_errors"] == 0
            assert r["gro2_bytes_written"] == r["gro2_file_growth_bytes"] == 808
            soak.validate_process_metrics(r, True)
            soak.validate_witness(r, True, rotate)
            soak.validate_archive_reads(r, t["packed_bytes_per_copy"], packed=True,
                                        tiered=tiered, rotations=rotate)
            if tiered:
                checks.check_pair(r, i, revision, revision)
            else:
                # Both revisions combine four adjacent Plan reads. Only
                # the read granularity differs. Rotation adds 21 comparisons.
                saved = 4 if revision in (SCOPED_FULL, BLOCK_READS) else 0
                scans = 21 * (1 + rotate) - saved
                assert r["gro2_archive_compare_bytes"] == scans * t["packed_bytes_per_copy"]
                if not rotate:
                    size = t["packed_bytes_per_copy"] + 408 + (i // 2048) * (4096 * 404 + 480)
                    assert r["gro2_archive_bytes_read"] == scans * size
                requests = 20 + 2 * (i == 0) + 5 * rotate - saved
                assert r["gro2_process_requests"] == requests
                assert r["gro2_quorum_transactions"] == requests + 4 + 2 * rotate
                assert r["gro2_active_ready_reads"] == 13 - saved and not r["gro2_historical_ready_reads"]
                assert [r[f"gro2_{k}_calls"] for k in ("observe", "prepare", "commit", "other")] == [
                    requests, 2 + rotate, 2 + rotate, 0]
        totals = {k: sum(r["gro2_" + k] for r in rows) for k in (
            "process_requests", "process_read_bytes", "process_cpu_ns", "quorum_transactions",
            "quorum_ns", "witness_syncs", "audit_payload_bytes")}
        assert all(t["gro2_" + k + "_total"] == v for k, v in totals.items())
        totals["archive_bytes_read"] = sum(r["gro2_archive_bytes_read"] for r in rows)
        totals["packed_bytes_per_copy"] = t["packed_bytes_per_copy"]
        totals["durable_syncs"] = t["gro2_successful_durable_syncs_total"]
        assert totals["durable_syncs"] == 2 * len(rows)
        samples = dict(completed_ns=[r["completed_ns"] for r in rows],
                       processing_ns=[r["completed_ns"] - r["started_ns"] for r in rows],
                       roundtrip_ns=[r["gro2_process_roundtrip_ns"] for r in rows],
                       route_service_ns=[r["ready_service_ns"] + r["claim_service_ns"] for r in rows])
        stats = calculate(samples, rate, sec)
        assert stats["already_due"] == t["serial_driver_clock"]["already_due"]
        for key in ("completed_in_offer_window", "completed_per_10s_in_offer_window", "fixed_min_1s",
                    "rolling_min_1s", "rolling_min_1s_start_ms", "rolling_deficit"):
            if key == "rolling_deficit" and revision != REVISION and key not in t:
                continue  # Legacy report, still compute and independently check the deficit.
            assert stats[key] == t[key], (label, sec, key)
        assert stats["quantiles_ns"]["route_service"][:3] == [
            t[f"route_service_pair_{p}_ns"] for p in ("p50", "p99", "p99_9")]
        results.append(dict(seconds=sec, rate=rate, revision=revision, binary=t["binary_sha256"],
                            raw_sha256=sha256(raw).hexdigest(), totals=totals, stats=stats, samples=samples))
    status = root / (label + ".status")
    if status.exists():
        passed = all(t["stats"]["rolling_min_1s"] >= 20 and
                     t["stats"]["completed_in_offer_window"] == rate * t["seconds"] for t in results)
        assert int(status.read_text()) == int(not passed)
    return results


def verify(data, host, capture=False):
    assert data.keys() == RUNS.keys()
    assert {t["binary"] for group in data.values() for t in group} == {
        "8e355c727b28236e6b508f64fda4002dbc56eb1708a59d456b047b115cb89b94"}
    # Same 600 pairs, different budgets. Separate background audit traffic.
    full, tiered = (data[k][0]["totals"] for k in ("full", "gate"))
    assert full["packed_bytes_per_copy"] == tiered["packed_bytes_per_copy"] == 3987010
    assert full["archive_bytes_read"] == 21 * (3987010 + 408) * 600
    assert tiered["archive_bytes_read"] == 2040 * 600
    assert full["process_read_bytes"] == 107220346400
    assert tiered["process_read_bytes"] == 3813185600
    for paced, busy in zip(data["gate"], data["saturated"]):
        arrivals = paced["samples"]["completed_ns"]
        loaded = busy["samples"]["completed_ns"]
        diag = soak.tiered_diagnostics(paced["seconds"], arrivals, loaded)
        # Independent enumeration includes the post-offer busy tail.
        assert busy["stats"]["longest_overdue"] == len(loaded) - 1
        ms = [value // 1_000_000 for value in loaded]
        assert diag["capacity_min_1s"] == min(
            bisect_left(ms, i+1000) - bisect_left(ms, i) for i in range(ms[-1]-999))
        assert diag["outstanding_at_deadline"] == len(arrivals) - paced["stats"]["completed_in_offer_window"]
        assert diag["response_p99_ns"] == paced["stats"]["quantiles_ns"]["schedule_to_finish"][1]
        if capture:
            paced["diagnostics"] = diag
        else:
            assert diag == paced["diagnostics"]
            print(host, paced["seconds"], "tiered", diag)
    for label, (rate, durations) in RUNS.items():
        assert [t["seconds"] for t in data[label]] == durations
        for t in data[label]:
            assert t["revision"] == REVISION and t["rate"] == rate
            assert all(re.fullmatch("[0-9a-f]{64}", t[k]) for k in ("binary", "raw_sha256"))
            n, totals = rate * t["seconds"], t["totals"]
            rotations = (n - 1) // 2048
            assert totals["durable_syncs"] == 2 * n and totals["witness_syncs"] == 2 * n + rotations
            if label != "full":
                assert totals["process_requests"] == 14 * n + 2 + 6 * rotations
                assert totals["quorum_transactions"] == 18 * n + 2 + 8 * rotations
            if not capture:
                sec, stats = t["seconds"], t["stats"]
                assert calculate(t["samples"], rate, sec) == stats
                count = stats["completed_in_offer_window"]
                below = stats["rolling_deficit"]["windows_below_target"]
                result = "PASS" if count == rate * sec and not below else "FAIL"
                print(host, label, sec, f"{count}/{rate * sec}", stats["rolling_min_1s"], below,
                      "diagnostic" if label == "saturated" else result)


def main():
    if not __debug__ or len(sys.argv) > 2:
        raise RuntimeError("Use python3 -B audit.py [RAW_DIRECTORY] with assertions enabled")
    if len(sys.argv) == 2:
        data = {k: read_run(Path(sys.argv[1]), k) for k in RUNS}
        verify(data, "", capture=True)
        print(checks.format_samples(data))
    else:
        for host in ("A", "B"):
            verify(json.loads((HERE / f"samples-{host}.json").read_text()), host)


if __name__ == "__main__":
    main()
