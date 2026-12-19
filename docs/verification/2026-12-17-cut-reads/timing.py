"""Audit serial benchmark timing, including the deadline and strict rolling minimum."""
from bisect import bisect_left
import hashlib
import json
import sys
import math
from pathlib import Path

from verify import ROOT, checks

sys.path.insert(0, str(ROOT.parents[2] / "tools"))
import gro2_persistent_soak as soak

REVISION = "4afe3dfb4c4444e495ac42509d8cdd8ad9195827"
RUNS = {"keptgate": (20, [30, 300]), "margin": (25, [10, 90]), "saturated": (100, [5, 25])}


def quantiles(ns):
    ordered = sorted(ns)
    n = len(ordered)
    return [ordered[math.ceil(n * p) - 1] for p in (.5, .99, .999, 1)]


def missed_windows(stamps, lag, rotated, counts):
    """Classify paced 20/s misses without assigning causes to overlapping timers."""
    assert len(stamps) == len(lag) == len(rotated)
    groups = {"all_before_next_offer": 0, "includes_rotation": 0, "other": 0}
    example = None
    for i, count in enumerate(counts):
        if count >= 20:
            continue
        # Last before start and the 20th completion from start (if present).
        left = bisect_left(stamps, i) - 1
        right = left + 20
        if any(rotated[max(0, left):right+1]):
            groups["includes_rotation"] += 1
        elif left >= 0 and right < len(stamps) and max(lag[left:right+1]) < 50_000_000:
            assert stamps[left] < i and stamps[right] >= i + 1000
            assert stamps[right] - stamps[left] > 1000
            groups["all_before_next_offer"] += 1
            if example is None:
                example = dict(start_ms=i, first_index=left+1, count=count,
                               before_ms=stamps[left], twentieth_ms=stamps[right],
                               max_lag_ns=max(lag[left:right+1]))
        else:
            groups["other"] += 1
    assert sum(groups.values()) == sum(n < 20 for n in counts)
    return dict(groups=groups, example=example)


def measure(rows, rate, sec):
    # A new pair cannot start before the previous one completes. Work before
    # the next deadline does not cause backlog. Keep the observer gap separate.
    finish = [r["completed_ns"] for r in rows]
    stamps = [x // 1_000_000 for x in finish]
    start = [r["started_ns"] for r in rows]
    planned = [i * 1_000_000_000 // rate for i in range(len(rows))]
    previous = [0] + finish[:-1]
    work = [max(0, p - due) for p, due in zip(previous, planned)]
    gap = [s - max(p, due) for s, p, due in zip(start, previous, planned)]
    service = [e - s for s, e in zip(start, finish)]
    response = [e - due for e, due in zip(finish, planned)]
    assert min(gap) >= 0 and min(service) > 0
    assert all(a + b + c == z for a, b, c, z in zip(work, gap, service, response))
    for i, r in enumerate(rows):
        assert r["elapsed_ms"] == stamps[i] and r["scheduled_ns"] == planned[i]
        assert r["completed_pairs"] == r["offered_pairs"] == i + 1
        assert r["gro2_durable_syncs"] == 2 and r["gro2_write_measurement_errors"] == 0
        assert r["gro2_process_roundtrip_ns"] >= r["gro2_process_service_ns"] >= r["gro2_quorum_ns"]
        assert r["gro2_quorum_ns"] == sum(r[f"gro2_{phase}_ns"] for phase in
                                          ("observe", "prepare", "commit", "other"))
        checks.check_pair(r, i, REVISION, REVISION)
    groups = dict(previous_work=work, dispatch_gap=gap, processing=service,
                  schedule_to_finish=response)
    # These timers may overlap. Do not add them into an end-to-end total.
    for key in ("queue", "service", "fsync"):
        groups["route_" + key] = [r[f"ready_{key}_ns"] + r[f"claim_{key}_ns"] for r in rows]
    for key in ("gro2_quorum_ns", "gro2_cut_store_verify_ns", "gro2_process_roundtrip_ns",
                "gro2_process_cpu_ns", "gro2_process_service_ns", "gro2_observe_ns",
                "gro2_prepare_ns", "gro2_commit_ns"):
        groups[key[:-3]] = [r[key] for r in rows]
    counts = [bisect_left(stamps, i + 1000) - bisect_left(stamps, i)
              for i in range(sec * 1000 - 999)]
    worst_start = counts.index(min(counts))
    slow = service.index(max(service))
    due = sum(delay > 0 for delay in work)
    stop = bisect_left(stamps, 1000 * sec)
    assert due == sum(e > deadline for e, deadline in zip(finish, planned[1:]))
    # Rate achieved while the absolute schedule was continuously behind.
    # No paced idle time is removed from the selected interval.
    longest = run = end = 0
    for i, lag in enumerate(work):
        run = run + 1 if lag else 0
        if run > longest:
            longest, end = run, i
    busy_ns = finish[end] - finish[end - longest]
    rotated = [r["manifest_commits"] for r in rows]
    rotation_ms = [[i+1, service[i]/1e6] for i, flag in enumerate(rotated) if flag]
    misses = missed_windows(stamps, response, rotated, counts) if rate == 20 else None
    segments = {}
    if rate == 20 and sec == 300:
        for name, lo, hi in (("early", 2, 201), ("late", 1849, 2048)):
            indexes = [i for i in range(len(rows)) if lo <= i % 2048 + 1 <= hi]
            segments[name] = dict(
                count=len(indexes), processing_ns=sum(service[i] for i in indexes),
                **{k: sum(rows[i][k] for i in indexes)
                   for k in ("gro2_process_read_bytes", "gro2_process_cpu_ns",
                             "gro2_quorum_ns", "gro2_cut_store_verify_ns")})
    return dict(seconds=sec, rate=rate, count=len(rows), on_time=stop,
                active_segments=segments,
                rotation_ms=rotation_ms, misses=misses,
                rolling_min=min(counts), worst_ms=worst_start, windows=len(counts),
                below_20=sum(c < 20 for c in counts), last_ns=finish[-1], already_due=due,
                longest_overdue=longest, overdue_span_ns=busy_ns,
                overdue_pairs_per_sec=longest * 1e9 / busy_ns if longest else None,
                worst_pair=slow + 1, worst_pair_ns={k: v[slow] for k, v in groups.items()},
                quantiles_ns={k: quantiles(v) for k, v in groups.items()},
                elapsed_ms=stamps)


def read_run(folder, label):
    rate, durations = RUNS[label] if label != "long25" else (25, [30, 300])
    report = json.loads((folder / "persistent-soak-report.json").read_text())
    assert report["require_on_time"] and report["require_rolling_pps"] == 20
    assert [t["duration_seconds"] for t in report["trials"]] == durations
    output = []
    for t in report["trials"]:
        sec = t["duration_seconds"]
        assert t["source_revision"] == REVISION and not t["working_tree_status"]
        assert t["dirty_diff_sha256"] == hashlib.sha256(b"").hexdigest()
        assert t["history_format"] == "packed-varied-tiered" and t["initial_history_pairs"] == 41527
        assert t["active_segment_frames"] == 4096 and t["offered_rate_pairs_per_second"] == rate
        file = folder / Path(t["raw_samples"]).name
        with file.open() as stream:
            rows = [r for r in map(json.loads, stream) if r["type"] == "sample"]
        assert len(rows) == sec * rate
        assert soak.serial_clock_summary(rows, rate) == t["serial_driver_clock"]
        result = measure(rows, rate, sec)
        assert result["already_due"] == t["serial_driver_clock"]["already_due"]
        assert result["rolling_min"] == t["rolling_min_1s"]
        assert result["worst_ms"] == t["rolling_min_1s_start_ms"]
        assert result["on_time"] == t["completed_in_offer_window"]
        output.append(dict(binary=t["binary_sha256"],
                           raw_sha256=hashlib.sha256(file.read_bytes()).hexdigest(),
                           **result))
    return output


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Run with assertions enabled")
    if len(sys.argv) > 1:
        base = Path(sys.argv[1])
        data = {k: read_run(base / k, k) for k in RUNS}
        if (base / "long25").is_dir():
            data["long25"] = read_run(base / "long25", "long25")
        assert len({r["binary"] for group in data.values() for r in group}) == 1
        print(checks.format_samples(data))
    else:
        data = json.loads((ROOT / "timing.json").read_text())
        assert data.keys() == RUNS.keys()
        assert len({r["binary"] for group in data.values() for r in group}) == 1
        for label, (rate, durations) in RUNS.items():
            assert [r["seconds"] for r in data[label]] == durations
            for r in data[label]:
                stamps = r["elapsed_ms"]
                assert stamps == sorted(stamps) and len(stamps) == r["count"] == rate*r["seconds"]
                assert r["rate"] == rate and stamps[-1] == r["last_ns"] // 1_000_000
                result = soak.completion_windows(stamps, r["seconds"])
                assert r["rolling_min"] == result["rolling_min_1s"]
                assert r["worst_ms"] == result["rolling_min_1s_start_ms"]
                assert r["on_time"] == result["completed_in_offer_window"]
                assert r["below_20"] == sum(
                    bisect_left(stamps, i+1000) - bisect_left(stamps, i) < 20
                    for i in range(r["seconds"] * 1000 - 999))
                if label == "keptgate":
                    assert sum(r["misses"]["groups"].values()) == r["below_20"]
                print(label, r["seconds"], r["on_time"], r["count"],
                      r["rolling_min"], r["below_20"])
