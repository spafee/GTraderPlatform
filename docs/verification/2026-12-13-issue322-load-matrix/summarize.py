"""Audit GRO2 persistent-soak reports and produce a CSV from raw completions."""
import csv
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
writer = csv.writer(sys.stdout, lineterminator="\n")
layer_keys = ("gro2_archive_validation_ns", "gro2_archive_hash_ns", "gro2_cut_store_verify_ns",
              "ready_queue_ns", "claim_queue_ns", "ready_fsync_ns", "claim_fsync_ns",
              "ready_owner_submit_ns", "claim_owner_submit_ns")
quantiles = (("p50", 500), ("p99", 990), ("p99_9", 999))
writer.writerow(["history_pairs", "target_pps", "target_seconds", "pairs", "elapsed_ms",
                 "pairs_per_second_to_last_completion", "final_lag_ms", "service_p50_ns",
                 "service_p99_ns", "service_p99_9_ns", "rss_sample_peak_bytes", "queue_peak",
                 *[f"{key}_{label}" for key in layer_keys for label, _ in quantiles],
                 "archive_inclusive_ns", "archive_hash_subset_ns", "cut_verify_ns"])
identity = None
missing = []
for history in (256, 4096, 32768):
    for rate in (1, 20):
        directory = root / f"{history}-{rate}"
        report = directory / "persistent-soak-report.json"
        if not report.exists():
            missing.append(directory.name)
            continue
        trials = json.loads(report.read_text())["trials"]
        if len(trials) != 2:
            raise ValueError(report)
        for duration, trial in zip((10, 30), trials):
            current = trial["source_revision"], trial["binary_sha256"]
            identity = identity or current
            raw = directory / f"persistent-soak-{duration}s-{rate}pps.jsonl"
            rows = [json.loads(line) for line in raw.read_text().splitlines()]
            samples = [s for s in rows if s["type"] == "sample"]
            count = duration * rate
            if (trial["dirty_diff_sha256"] != "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" or
                    trial["build_type"] != "Release" or trial["active_segment_frames"] != 64 or
                    trial["archive_segment_frames"] != 128 or Path(trial["raw_samples"]).name != raw.name):
                raise ValueError(f"unexpected build or geometry in {report}")
            if (identity != current or trial["initial_history_pairs"] != history or
                    trial["offered_rate_pairs_per_second"] != rate or
                    trial["duration_seconds"] != duration or
                    trial["expected_and_completed_pairs"] != count or len(samples) != count):
                raise ValueError(raw)
            for i, s in enumerate(samples, 1):
                size = 2 * s["gro2_frame_bytes"]
                if (s["completed_pairs"] != i or s["active_segment_frames"] != 64 or
                        s["archive_segment_frames"] != 128 or
                        s["logical_route_offset_bytes"] != size * (history + i) or
                        s["gro2_bytes_written"] != size or s["gro2_durable_syncs"] != 2 or
                        s["gro2_write_measurement_errors"] or s["gro2_file_growth_bytes"] != size or
                        s["route_frame_bytes_appended"] != size * i or
                        s["rotations_started"] != (2 * i - 1) // 64 or
                        s["rotations_finished"] != (2 * i - 1) // 64 or
                        s["gro2_archive_hash_ns"] > s["gro2_archive_validation_ns"]):
                    raise ValueError((raw, i))
            layer_summary = []
            for key in layer_keys:
                if key.endswith("owner_submit_ns") and current[0] == "ceab205b3a3a5f676d5c528f53622879bd9c85d0":
                    layer_summary.extend([""] * len(quantiles))
                    continue
                values = sorted(s[key] for s in samples)
                if values[0] < 0:
                    raise ValueError((raw, key))
                for label, p in quantiles:
                    measured = values[(count * p - 1) // 1000]
                    if trial["layer_latency_ns"][key][label] != measured:
                        raise ValueError((raw, key, label))
                    layer_summary.append(measured)
            totals = [sum(s[key] for s in samples) for key in layer_keys[:3]]
            rss = [row["rss_bytes"] for row in rows if row["type"] == "rss_sample"
                   and row.get("steady_window") and row.get("rss_bytes") is not None]
            queue = max(s["request_depth"] + s["completion_depth"] + s["unresolved"]
                        for s in samples)
            if max(rss, default=None) != trial["rss_observed_peak_bytes"] or queue != trial["queue_depth_peak"]:
                raise ValueError(f"resource counters differ in {raw}")
            elapsed = samples[-1]["elapsed_ms"]
            lag = max(0, elapsed - (count - 1) * 1000 // rate)
            times = sorted(s["ready_service_ns"] + s["claim_service_ns"] for s in samples)
            percentiles = [times[(count * p - 1) // 1000] for p in (500, 990, 999)]
            if (elapsed != trial["last_completion_ms"] or lag != trial["producer_schedule_lag_final_ms"]
                    or percentiles != [trial[f"route_service_pair_p{p}_ns"] for p in ("50", "99", "99_9")]):
                raise ValueError(raw)
            writer.writerow([history, rate, duration, count, elapsed, round(count * 1000 / elapsed, 3),
                             lag, *percentiles, trial["rss_observed_peak_bytes"], trial["queue_depth_peak"],
                             *layer_summary, *totals])
if missing:
    sys.exit(f"Missing reports: {missing}")
