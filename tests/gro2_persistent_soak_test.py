import csv
import gzip
import io
import itertools
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import gro2_persistent_soak
import gro2_quorum_lab


class ReservedPerformanceTest(unittest.TestCase):
    def test_rolling_deficit_with_all_responses_inside_budget(self):
        rows = self.samples()
        for i, row in enumerate(rows):
            row["completed_ns"] = row["scheduled_ns"] + (11 if i == 20 else 10)*1_000_000
            row["elapsed_ms"] = row["completed_ns"] // 1_000_000
        result = gro2_persistent_soak.reserved_pacing(rows)
        self.assertEqual(result, dict(response_over_50ms=0, processing_over_50ms=0,
                                      worst_start_ms=11, worst_completed=19,
                                      pending_before=0, pending_after=1))

    @staticmethod
    def samples(step=0, second=49_999_999):
        # Synthetic counters exercise the classifier, not storage acceptance.
        result = []
        for i in range(6000):
            gen, slot = divmod(i, 2048)
            rotation = int(gen > 0 and not slot)
            start = i * 50_000_000
            finish = start + (second if i == 4096 else 49_999_999)
            archive = 200_000_000 + gen*step + 1000*rotation
            wal = 200_000_000 + slot*1000
            result.append(dict(type="sample", completed_pairs=i+1, elapsed_ms=finish//1_000_000,
                               scheduled_ns=start, started_ns=start, completed_ns=finish,
                               active_segment_frames=4096, packed_history_bytes=3987010,
                               gro2_frame_bytes=404, rotations_started=gen, rotations_finished=gen,
                               manifest_commits=rotation, gro2_tiered_checks=0, unresolved=0,
                               gro2_process_requests=16, gro2_quorum_transactions=20,
                               gro2_archive_compare_bytes=(42 if rotation else 17)*3987010,
                               gro2_process_read_bytes=archive+wal, gro2_archive_bytes_read=archive,
                               gro2_bytes_read=wal))
        return result

    def test_same_position_growth_and_strict_rotation_boundary(self):
        check = gro2_persistent_soak.reserved_performance
        flat = check(self.samples())
        self.assertEqual(flat["failures"], [])
        self.assertEqual(flat["second_rotation_pair"], 4097)
        self.assertEqual(check(self.samples(second=50_000_000))["failures"],
                         ["second_rotation_pair_ns"])
        rows = self.samples(step=28171632)
        report = check(rows)
        self.assertEqual(report["failures"], ["gro2_process_read_bytes", "gro2_archive_bytes_read"])
        for cost in report["read_growth"].values():
            self.assertEqual(cost["finding"], "constant_positive_step")
            self.assertEqual(cost["adjacent_generation_deltas"],
                             [dict(samples=n, minimum=28171632, maximum=28171632)
                              for n in (2047, 1903)])
        # An offsetting change in the WAL must not hide archive growth.
        for row in rows:
            change = row["rotations_finished"] * 28171632
            row["gro2_bytes_read"] -= change
            row["gro2_process_read_bytes"] -= change
        self.assertEqual(check(rows)["failures"], ["gro2_archive_bytes_read"])
        rows[-1]["gro2_archive_bytes_read"] += 1
        rows[-1]["gro2_bytes_read"] -= 1
        self.assertEqual(check(rows)["read_growth"]["gro2_archive_bytes_read"]["finding"],
                         "inconclusive")

    def test_invalid_evidence(self):
        rows = self.samples()
        check = gro2_persistent_soak.reserved_performance
        with self.assertRaises(RuntimeError):
            check(rows[:-1])
        for i, key in [(0, "started_ns"), (4096, "manifest_commits"),
                       (4097, "gro2_process_read_bytes"), (5999, "gro2_process_requests"),
                       (2, "gro2_archive_compare_bytes"), (2048, "rotations_finished")]:
            with self.subTest(i=i, key=key), self.assertRaises(RuntimeError):
                check(rows[:i] + [dict(rows[i], **{key: False})] + rows[i+1:])

    def test_lab_replays_standard_profile_even_if_throughput_passes(self):
        rows = self.samples(step=123)
        with tempfile.TemporaryDirectory() as out:
            root = Path(out)
            args = gro2_quorum_lab.parse_args(["--soak", "--leader", "--reserved-append",
                "--build", out, "--etcd-dir", out, "--output-dir", out])
            argv = ["soak", "--binary", sys.executable, "--output-dir", out,
                    "--durations", "30", "300", "--rate", "20", "--history-pairs", "41527",
                    "--active-segment-frames", "4096", "--history-format", "packed-varied-reserved",
                    "--quorum-cluster-id", "17", "--quorum-port", "1234",
                    "--require-on-time", "--require-rolling-pps", "20"]
            reports = [dict(duration_seconds=d, offered_rate_pairs_per_second=20,
                            completed_in_offer_window=20*d, rolling_min_1s=20,
                            gro2_quorum_endpoint="127.0.0.1:1234", gro2_quorum_cluster_id="17",
                            rss_first_half_median_bytes=None, rss_second_half_median_bytes=None,
                            route_service_trend="inconclusive") for d in (30, 300)]
            reports[1]["reserved_performance"] = gro2_persistent_soak.reserved_performance(rows)
            with (mock.patch.object(sys, "argv", argv),
                  mock.patch.object(gro2_persistent_soak, "run_trial", side_effect=reports),
                  mock.patch.object(gro2_persistent_soak, "run_metadata", return_value="test"),
                  mock.patch("sys.stdout", new_callable=io.StringIO),
                  mock.patch("sys.stderr", new_callable=io.StringIO) as errors):
                self.assertEqual(gro2_persistent_soak.main(), 0)
                self.assertIn("gro2_process_read_bytes", errors.getvalue())
            path = root/"persistent-soak-300s-20pps.jsonl"
            path.write_text("".join(json.dumps(r)+"\n" for r in rows))
            params = (root, args, "http://127.0.0.1:1234", 17)
            gro2_quorum_lab.check_comparison_report(*params, 0)
            with self.assertRaisesRegex(RuntimeError, "inconsistent comparison"):
                gro2_quorum_lab.check_comparison_report(*params, 1)
            summary = root/"persistent-soak-report.json"
            report = json.loads(summary.read_text())
            report["trials"][1]["reserved_performance"]["failures"] = []
            summary.write_text(json.dumps(report))
            with self.assertRaisesRegex(RuntimeError, "incomplete comparison"):
                gro2_quorum_lab.check_comparison_report(*params, 0)


class OfferWindowTest(unittest.TestCase):
    def test_read_slopes_separate_rotation_and_compare_matching_slots(self):
        # A partial second generation ends at slot three. No delta may use
        # either first slot, even when the very first pair has no rotation.
        rows = [dict(completed_pairs=i+1, rotations_finished=i//4,
                     gro2_bytes_read=n, gro2_archive_bytes_read=a,
                     gro2_cut_store_bytes_read=c)
                for i, (n, a, c) in enumerate([(97, 15, 1), (10, 15, 2), (14, 15, 3),
                                                (18, 15, 4), (199, 100, 1), (12, 23, 2),
                                                (16, 23, 3)])]
        measure = gro2_persistent_soak.read_slopes
        result = measure(rows, 8)
        self.assertEqual(result["archive_per_generation"], dict(count=2, minimum=8, maximum=8))
        self.assertEqual(result["read_per_pair"], dict(count=3, minimum=4, maximum=4))
        self.assertEqual(result["cut_per_pair"]["minimum"], 1)
        self.assertEqual(result["non_cut_per_pair"]["maximum"], 3)
        self.assertEqual(result["rotation_pairs"], 1)
        self.assertEqual(result["rotation_archive_bytes"], 100)
        self.assertEqual(result["rotation_read_bytes"], 199)
        self.assertEqual(measure(rows[:2], 8)["read_per_pair"],
                         dict(count=0, minimum=None, maximum=None))
        # A single regression must remain visible even if the mean cancels.
        rows[2]["gro2_bytes_read"] = 20
        self.assertEqual(measure(rows, 8)["read_per_pair"], dict(count=3, minimum=-2, maximum=10))
        for field in ("completed_pairs", "rotations_finished", "gro2_cut_store_bytes_read"):
            with self.assertRaises(RuntimeError):
                measure([rows[0], dict(rows[1], **{field: 99})], 8)

    def test_unaligned_segments_do_not_report_false_slopes(self):
        rows = [dict(completed_pairs=i+1, rotations_finished=(2*i+1)//3,
                     gro2_bytes_read=7, gro2_archive_bytes_read=9,
                     gro2_cut_store_bytes_read=1) for i in range(5)]
        result = gro2_persistent_soak.read_slopes(rows, 3)
        self.assertFalse(result["aligned"])
        self.assertEqual(result["rotation_pairs"], 3)
        self.assertIsNone(result["archive_per_generation"]["minimum"])
        self.assertIsNone(result["read_per_pair"]["maximum"])

    def test_witnessed_history_read_slopes_against_recorded_pairs(self):
        # Pin only this archived experiment. Future optimizations need not
        # reproduce the same cost, and these checks do not certify throughput.
        root = Path(__file__).resolve().parents[1] / "docs/verification/2026-12-20-gro2-worker-block"
        with (root / "results.csv").open(newline="") as file:
            expected = [r["run"] for r in csv.DictReader(file)]
        self.assertEqual(len(expected), 60)
        observed = []
        with gzip.open(root / "pairs.csv.gz", "rt", newline="") as file:
            for name, group in itertools.groupby(csv.DictReader(file), lambda r: r["run"]):
                observed.append(name)
                rows = [{k: int(v) for k, v in r.items() if k != "run"} for r in group]
                self.assertEqual(len(rows), 20*int(name.split("-")[-1]))
                result = gro2_persistent_soak.read_slopes(rows, 4096)
                rotations = (len(rows)-1)//2048
                self.assertEqual(result["rotation_pairs"], rotations)
                count = len(rows)-2*(1+rotations)
                for label, delta in (("read_per_pair", 31848), ("cut_per_pair", 14880),
                                     ("non_cut_per_pair", 16968)):
                    self.assertEqual(result[label], dict(count=count, minimum=delta, maximum=delta), name)
                if rotations:
                    self.assertEqual(result["archive_per_generation"],
                                     dict(count=3950, minimum=34760544, maximum=34760544), name)
                    self.assertEqual(result["rotation_read_bytes"], 382592336)
                    self.assertEqual(result["rotation_archive_bytes"], 536582348)
                else:
                    self.assertEqual(result["archive_per_generation"]["count"], 0)
        self.assertEqual(observed, expected)

    def test_claim_fence_scope_and_missing_old_metrics(self):
        summary = gro2_persistent_soak.claim_fence_summary
        field = "claim_fence_acquire_ns"
        old = {"claim_service_ns": 12}
        self.assertIsNone(summary([old]))
        row = {**old, field: 8}
        self.assertEqual(summary([{**old, field: 0}, row, row]), {
            "samples": 3, "acquire_total_ns": 16, "acquire_p50_ns": 8,
            "acquire_p99_ns": 8, "acquire_max_ns": 8, "first_peak_pair": 2})
        for bad in (old, {field: 1}, *({**old, field: v} for v in (True, -1, 13, 2.5))):
            with self.assertRaises(ValueError):
                summary([row, bad])

    def test_failed_batch_keeps_partial_progress_and_reason(self):
        marker = ("persistent owner batch failure reason=deadline index=1 "
                  "owner_stage=9 completed=0 stopped=0 elapsed_ns=5000000000")
        for message in (marker, "persistent owner fault index=1 request_depth=0"):
            with self.subTest(message=message):
                self.check_failed_batch(message)

    def check_failed_batch(self, marker):
        child = ("import sys; "
                 "print('{\"type\":\"steady_start\",\"utc_ms\":100}'); "
                 "print('{\"type\":\"sample\",\"completed_pairs\":1,\"fixture_bytes\":32}'); "
                 f"print({marker!r}, file=sys.stderr); "
                 "print('unrelated diagnostics', file=sys.stderr); sys.exit(7)")
        popen = subprocess.Popen

        def make_fixture(args, **kwargs):
            if args[0] == "mock-owner":
                return popen([sys.executable, "-c", child], **kwargs)
            return popen(args, **kwargs)

        with tempfile.TemporaryDirectory() as out, mock.patch.object(
                gro2_persistent_soak.subprocess, "Popen", side_effect=make_fixture):
            with self.assertRaisesRegex(RuntimeError, "fixture exited 7"):
                gro2_persistent_soak.run_trial(Path("mock-owner"), Path(out), 1, 2,
                                               0.1, 512 * 1024 * 1024, "test", "test")
            raw = Path(out) / "persistent-soak-1s-2pps.jsonl"
            rows = [json.loads(line) for line in raw.read_text().splitlines()]
            self.assertEqual(rows[-1], {"type": "fixture_failure", "exit_code": 7,
                                        "completed_pairs": 1, "expected_pairs": 2,
                                        "owner_diagnostic": marker})
            self.assertEqual(sum(r["type"] == "sample" for r in rows), 1)
            self.assertFalse((Path(out) / "persistent-soak-report.json").exists())


    def test_tiered_distinguishes_pacing_from_capacity(self):
        # Every response arrives before the next offer, yet a 1ms shift
        # can put only 19 finishes inside a paced second.
        paced = [50*i + 10 + (i == 20) for i in range(600)]
        self.assertEqual(gro2_persistent_soak.completion_windows(paced, 30)["rolling_min_1s"], 19)
        busy = [(i+1)*25_000_000 for i in range(600)]
        result = gro2_persistent_soak.tiered_diagnostics(30, [v*10**6 for v in paced], busy)
        self.assertTrue(result["capacity_met"] and result["p99_within_interval"])
        self.assertEqual(result["capacity_min_1s"], 39)  # First second excludes 1000ms.
        self.assertEqual(result["overdue_episodes"], 0)
        self.assertEqual(result["outstanding_at_deadline"], 0)
        # A stall in the drain after the 6s offer period is still part of
        # the continuously busy interval. Never hide it in the early prefix.
        stalled = [v + (1_050_000_000 if i >= 400 else 0) for i, v in enumerate(busy)]
        result = gro2_persistent_soak.tiered_diagnostics(30, [v*10**6 for v in paced], stalled)
        self.assertEqual(result["capacity_min_1s"], 0)
        self.assertFalse(result["capacity_met"])

    def test_tiered_late_final_completion_and_recovery(self):
        paced = [(50*i+10)*10**6 for i in range(600)]
        paced[0:3] = [90_000_000, 105_000_000, 143_000_000]
        paced[-1] = 30_000_000_000
        busy = [(i+1)*25_000_000 for i in range(600)]
        result = gro2_persistent_soak.tiered_diagnostics(30, paced, busy)
        self.assertTrue(result["p99_within_interval"])
        self.assertEqual(result["max_recovered_ns"], 93_000_000)
        self.assertEqual(result["overdue_episodes"], 1)
        self.assertEqual(result["outstanding_at_deadline"], 1)
        paced[-1] += 1
        result = gro2_persistent_soak.tiered_diagnostics(30, paced, busy)
        self.assertEqual(result["open_overdue_since_ns"], 30_000_000_000)
        self.assertEqual(result["overdue_episodes"], 2)
        self.assertEqual(result["max_recovered_ns"], 93_000_000)

    def test_tiered_rejects_incomplete_or_idle_capacity_evidence(self):
        observe = gro2_persistent_soak.tiered_diagnostics
        paced = [(50*i+65)*10**6 for i in range(600)]
        busy = [(i+1)*25_000_000 for i in range(600)]
        for left, right in ((paced[:-1], busy), (paced, busy[:-1]), (paced[::-1], busy),
                            (paced, [True] + busy[1:]), ([1, 2] + paced[2:], busy)):
            with self.assertRaises(ValueError):
                observe(30, left, right)
        busy[0] = 9_000_000
        result = observe(30, paced, busy)
        self.assertIsNone(result["capacity_met"])
        self.assertFalse(result["p99_within_interval"])
        self.assertEqual(result["open_overdue_since_ns"], 50_000_000)

    def test_serial_clock_separates_previous_work_from_late_starts(self):
        rows = [
            dict(completed_pairs=1, scheduled_ns=0, started_ns=105, completed_ns=70_000_101,
                 elapsed_ms=70),
            dict(completed_pairs=2, scheduled_ns=50_000_000, started_ns=70_000_201,
                 completed_ns=88_000_000, elapsed_ms=88),
            dict(completed_pairs=3, scheduled_ns=100_000_000, started_ns=101_000_000,
                 completed_ns=118_000_001, elapsed_ms=118),
        ]
        old = gro2_persistent_soak.completion_windows([70, 88, 118], 1)
        result = gro2_persistent_soak.serial_clock_summary(rows, 20)
        self.assertEqual(result["already_due"], 1)
        self.assertEqual(result["previous_work"]["total_ns"], 20_000_101)
        self.assertEqual(result["dispatch_gap"]["total_ns"], 1_000_205)
        self.assertEqual(result["processing"]["p50_ns"], 17_999_799)
        self.assertEqual(result["schedule_to_finish"]["max_ns"], 70_000_101)
        self.assertEqual(sum(result[k]["total_ns"] for k in
                             ("previous_work", "dispatch_gap", "processing")),
                         result["schedule_to_finish"]["total_ns"])
        self.assertEqual(gro2_persistent_soak.completion_windows(
            [r["elapsed_ms"] for r in rows], 1), old)

    def test_serial_processing_phases_are_complete_and_conserved(self):
        summary = gro2_persistent_soak.serial_clock_summary
        phases = dict(before_ready_ns=1, ready_queue_ns=2, ready_service_ns=3,
                      ready_to_claim_ns=4, claim_queue_ns=5, claim_service_ns=6, after_claim_ns=7)
        a = dict(completed_pairs=1, scheduled_ns=0, started_ns=0,
                 completed_ns=28, elapsed_ms=0)
        b = dict(completed_pairs=2, scheduled_ns=50000000, started_ns=50000000,
                 completed_ns=50000029, elapsed_ms=50)
        self.assertNotIn("processing_phases", summary([a, b], 20))
        first = dict(a, **phases)
        second = dict(b, **phases)
        second["after_claim_ns"] += 1
        result = summary([first, second], 20)
        stats = result["processing_phases"]
        self.assertEqual(stats["after_claim"]["p99_ns"], 8)
        self.assertEqual(sum(v["total_ns"] for v in stats.values()), result["processing"]["total_ns"])
        for bad in ([a, second], [first, b], [phases],
                    [dict(first, before_ready_ns=True)], [dict(first, after_claim_ns=8)],
                    [dict(first, ready_queue_ns=-1, ready_service_ns=6)]):
            with self.assertRaises(RuntimeError):
                summary(bad, 20)

    def test_serial_clock_accepts_legacy_only_as_a_complete_stream(self):
        summary = gro2_persistent_soak.serial_clock_summary
        self.assertIsNone(summary([{"elapsed_ms": 1}], 3))
        a = dict(completed_pairs=1, scheduled_ns=0, started_ns=0,
                 completed_ns=400_000_000, elapsed_ms=400)
        b = dict(completed_pairs=2, scheduled_ns=333_333_333, started_ns=400_000_000,
                 completed_ns=400_000_001, elapsed_ms=400)
        self.assertEqual(summary([a, b], 3)["processing"]["max_ns"], 400_000_000)
        for change in ({"completed_pairs": 3}, {"scheduled_ns": 333_333_334},
                       {"started_ns": 399_999_999}, {"completed_ns": 399_999_999},
                       {"started_ns": None}, {"elapsed_ms": 401}, {"completed_ns": True}):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                summary([a, {**b, **change}], 3)
        for mixed in ([a, {"elapsed_ms": 400}], [{"elapsed_ms": 1}, b],
                      [{"started_ns": 0}]):
            with self.assertRaises(RuntimeError):
                summary(mixed, 3)

    def test_storage_boundaries_count_real_calls_without_claiming_replication(self):
        def pair(ipc, remote):
            return {"gro2_process_requests": ipc, "gro2_quorum_transactions": remote}

        profile = gro2_persistent_soak.storage_profile
        local = profile([pair(0, 0)], "packed-varied-witness")
        self.assertEqual(local["steps"], ["worker"])
        self.assertEqual(local["ipc_per_pair"]["max"], 0)
        child = profile([pair(20, 0), pair(21, 0)], "packed-varied-process")
        self.assertEqual(child["steps"], ["worker", "storage_process"])
        self.assertEqual(child["ipc_per_pair"]["mean"], 20.5)
        guarded = profile([pair(20, 24), pair(24, 28)], "packed-varied-tiered")
        self.assertEqual(guarded["steps"], ["worker", "storage_process", "quorum"])
        self.assertEqual(guarded["quorum_per_pair"]["max"], 28)
        self.assertEqual(guarded["quorum_per_pair"]["mean"], 26)
        self.assertFalse(guarded["independent_host_recovery_verified"])
        self.assertEqual(guarded["active_wal_payload_copies"], 1)
        self.assertEqual(guarded["packed_archive_copies"], 2)
        self.assertIsNone(profile([{}], "frames")["ipc_per_pair"])
        for rows, mode in (([pair(2, 0)], "packed-varied-witness"),
                           ([pair(0, 0)], "packed-varied-process"),
                           ([pair(1, 0)], "packed-varied-quorum"),
                           ([pair(0, 0), {}], "packed"),
                           ([], "packed-varied-process")):
            with self.subTest(mode=mode), self.assertRaises(RuntimeError):
                profile(rows, mode)

    def test_counts_half_open_windows_and_excludes_drain(self):
        counts = gro2_persistent_soak.offer_window_counts
        self.assertEqual(counts([0, 9999, 10000, 20000, 20999, 21000, 24000], 21),
                         [2, 1, 2])
        self.assertEqual(counts([10000], 10), [0])
        for bad in ([-1], [True], [1.5], [22, 21]):
            with self.subTest(bad=bad), self.assertRaises(RuntimeError):
                counts(bad, 1)

    def test_rolling_minimum_scans_all_full_millisecond_windows(self):
        windows = gro2_persistent_soak.completion_windows
        for duration, stamps in (
            (1, [0, 999, 1000]), (2, [0, 0, 1999, 1999, 2000]),
            (2, [1, 1000, 1001, 2000]), (4, []),
            (2, [999, 2000, 2010]), (2, [0, 500, 1000, 1500]),
            (3, [0, 999, 1000, 1000, 1002, 2000, 3000, 3999]),
        ):
            with self.subTest(duration=duration, stamps=stamps):
                report = windows(stamps, duration)
                # Independent brute force oracle, including the last permitted start.
                counts = [sum(t <= x < t + 1000 for x in stamps)
                          for t in range((duration - 1) * 1000 + 1)]
                self.assertEqual(report["rolling_min_1s"], min(counts))
                self.assertEqual(report["rolling_min_1s_start_ms"], counts.index(min(counts)))
                self.assertEqual(report["fixed_min_1s"], min(counts[::1000]))
                self.assertEqual(report["completed_in_offer_window"],
                                 sum(x < 1000 * duration for x in stamps))
                for target in (1, 2, 3, 20):
                    checked = windows(stamps, duration, target)
                    audit = checked.pop("rolling_deficit")
                    self.assertEqual(checked, report)
                    gaps = [max(0, target - count) for count in counts]
                    self.assertEqual(audit["target_pps"], target)
                    self.assertEqual(audit["total_windows"], len(gaps))
                    self.assertEqual(audit["windows_below_target"], len(gaps) - gaps.count(0))
                    self.assertEqual(audit["missing_pair_windows"], sum(gaps))
                    self.assertEqual(audit["windows_by_deficit"],
                                     {str(g): gaps.count(g) for g in set(gaps)})
                    worst = audit["worst_window"]
                    self.assertEqual(worst["start_ms"], counts.index(min(counts)))
                    self.assertEqual(worst["completed_pairs"], min(counts))
                    self.assertEqual(worst["missing_pairs"], max(gaps))
        with self.assertRaises(ValueError):
            windows([], 0)
        with self.assertRaises(RuntimeError):
            windows([1001, 1000], 1)

    def test_deficit_reports_one_based_neighbors_without_counting_drain(self):
        windows = gro2_persistent_soak.completion_windows
        stamps = [0, 0, 1, 999, 1001, 1001, 2000]
        worst = windows(stamps, 2, 3)["rolling_deficit"]["worst_window"]
        self.assertEqual(worst, dict(
            start_ms=1, end_exclusive_ms=1001, completed_pairs=2, missing_pairs=1,
            before=dict(pair=2, elapsed_ms=0), first=dict(pair=3, elapsed_ms=1),
            last=dict(pair=4, elapsed_ms=999), after=dict(pair=5, elapsed_ms=1001)))
        empty = windows([1000], 1, 1)["rolling_deficit"]["worst_window"]
        self.assertEqual(empty, dict(
            start_ms=0, end_exclusive_ms=1000, completed_pairs=0, missing_pairs=1,
            before=None, first=None, last=None, after=dict(pair=1, elapsed_ms=1000)))
        # Force an incorrect minimum in the original binary-search calculation.
        with mock.patch.object(gro2_persistent_soak, "bisect_left", return_value=2):
            with self.assertRaisesRegex(RuntimeError, "rolling"):
                windows([0], 1, 1)

    def test_rolling_gate_catches_gap_even_when_fixed_counts_and_deadlines_pass(self):
        for minimum, status in ((1, 0), (2, 1)):
            with self.subTest(minimum=minimum), tempfile.TemporaryDirectory() as out:
                argv = ["soak", "--binary", sys.executable, "--output-dir", out,
                        "--durations", "1", "2", "--rate", "2", "--require-on-time",
                        "--require-rolling-pps", str(minimum)]
                reports = [dict(duration_seconds=i, offered_rate_pairs_per_second=2,
                                rss_first_half_median_bytes=None, rss_second_half_median_bytes=None,
                                route_service_trend="inconclusive",
                                **gro2_persistent_soak.completion_windows(stamps, i))
                           for i, stamps in enumerate(([0, 500], [0, 500, 1050, 1550]), 1)]
                with (
                    mock.patch.object(sys, "argv", argv),
                    mock.patch.object(gro2_persistent_soak, "run_trial", side_effect=reports) as run,
                    mock.patch.object(gro2_persistent_soak, "run_metadata", return_value="test"),
                    mock.patch("sys.stdout", new_callable=io.StringIO),
                    mock.patch("sys.stderr", new_callable=io.StringIO) as errors,
                ):
                    self.assertEqual(gro2_persistent_soak.main(), status)
                    self.assertEqual(run.call_args.kwargs["rolling_target"], minimum)
                    self.assertEqual(bool(errors.getvalue()), bool(status))
                report = json.loads((Path(out) / "persistent-soak-report.json").read_text())
                self.assertEqual(report["require_rolling_pps"], minimum)
                self.assertTrue(report["require_on_time"])
                self.assertEqual([r["fixed_min_1s"] for r in report["trials"]], [2, 2])
                self.assertEqual([r["rolling_min_1s"] for r in report["trials"]], [2, 1])

    def test_genesis_pair_limit_depends_on_the_encoding(self):
        self.assertEqual(gro2_persistent_soak.MAX_PACKED_HISTORY_PAIRS, 41_527)
        for fmt, limit in (("frames", 32_768), ("packed", 41_527), ("packed-varied", 41_527),
                           ("packed-varied-witness", 41_527), ("packed-varied-process", 41_527),
                           ("packed-varied-quorum", 41_527), ("packed-varied-tiered", 41_527)):
            for count in (limit, limit + 1):
                with self.subTest(fmt=fmt, count=count), tempfile.TemporaryDirectory() as out:
                    argv = ["soak", "--binary", sys.executable, "--output-dir", out,
                            "--durations", "1", "2", "--rate", "1",
                            "--history-format", fmt, "--history-pairs", str(count)]
                    if fmt in ("packed-varied-quorum", "packed-varied-tiered"):
                        argv += ["--quorum-port", "65535", "--quorum-cluster-id", str(2**64 - 1)]
                    with (
                        mock.patch.object(sys, "argv", argv),
                        mock.patch.object(gro2_persistent_soak, "run_trial",
                                          side_effect=RuntimeError("accepted")) as run,
                        mock.patch.object(gro2_persistent_soak, "run_metadata", return_value="test"),
                        mock.patch("sys.stderr", new_callable=io.StringIO),
                    ):
                        if count == limit:
                            with self.assertRaisesRegex(RuntimeError, "accepted"):
                                gro2_persistent_soak.main()
                            run.assert_called_once()
                        else:
                            with self.assertRaises(SystemExit) as error:
                                gro2_persistent_soak.main()
                            self.assertEqual(error.exception.code, 2)
                            run.assert_not_called()

    def test_quorum_cli_validates_before_launching_either_process(self):
        quorum = "packed-varied-quorum"
        invalid = [(quorum, None, None), (quorum, "1234", None), (quorum, None, "1"),
                   ("packed-varied-process", "1234", "1"), ("packed", None, "1"),
                   ("frames", "1234", None)]
        invalid += [(quorum, port, "1") for port in ("0", "65536", "-1", "+1", "1_2", "1 ")]
        invalid += [(quorum, "1", cluster) for cluster in
                    ("0", "-1", "+1", "1_2", "0xff", "１", " 1", str(2**64))]
        invalid += [("packed-varied-tiered", port, cluster)
                    for fmt, port, cluster in invalid if fmt == quorum]
        with tempfile.TemporaryDirectory() as out:
            for fmt, port, cluster in invalid:
                argv = ["soak", "--binary", sys.executable, "--output-dir", out,
                        "--durations", "1", "2", "--rate", "1",
                        "--history-format", fmt, "--history-pairs", "1"]
                if port is not None:
                    argv.extend(["--quorum-port", port])
                if cluster is not None:
                    argv.extend(["--quorum-cluster-id", cluster])
                with (
                    self.subTest(fmt=fmt, port=port, cluster=cluster),
                    mock.patch.object(sys, "argv", argv),
                    mock.patch.object(gro2_persistent_soak, "run_trial") as run,
                    mock.patch.object(gro2_persistent_soak, "run_metadata", return_value="test"),
                    mock.patch("sys.stderr", new_callable=io.StringIO),
                    self.assertRaises(SystemExit) as error,
                ):
                    gro2_persistent_soak.main()
                self.assertEqual(error.exception.code, 2)
                run.assert_not_called()

    def test_quorum_cli_passes_only_port_then_cluster_to_fixture(self):
        with tempfile.TemporaryDirectory() as out:
            argv = ["soak", "--binary", sys.executable, "--output-dir", out,
                    "--durations", "1", "2", "--rate", "1",
                    "--history-format", "packed-varied-quorum", "--history-pairs", "41527",
                    "--quorum-port", "1", "--quorum-cluster-id", str(2**64 - 1)]
            with (
                mock.patch.object(sys, "argv", argv),
                mock.patch.object(gro2_persistent_soak, "run_metadata", return_value="test"),
                mock.patch.object(subprocess, "Popen", side_effect=RuntimeError("fixture")) as popen,
                self.assertRaisesRegex(RuntimeError, "fixture"),
            ):
                gro2_persistent_soak.main()
            self.assertEqual(popen.call_args.args[0][1:], [
                "owner-loop-soak", "1", "1", "1", "41527", "packed-varied-quorum", "1",
                str(2**64 - 1)])

    def test_reserved_refresh_experiment_is_separate_from_performance_gate(self):
        argv = ["--etcd-dir", ".", "--build", ".", "--output-dir", ".", "--refresh-admission"]
        self.assertTrue(gro2_quorum_lab.parse_args(argv).refresh_admission)
        for extra in (["--soak"], ["--tiered"], ["--reserved-append"]):
            with mock.patch("sys.stderr", new_callable=io.StringIO), self.assertRaises(SystemExit):
                gro2_quorum_lab.parse_args(argv + extra)

    def test_leader_soak_pins_term_and_requires_a_complete_report(self):
        with tempfile.TemporaryDirectory() as out:
            argv = ["--etcd-dir", out, "--build", out, "--output-dir", out, "--leader"]
            for extra in ([], ["--soak", "--compare-endpoints"]):
                with mock.patch("sys.stderr", new_callable=io.StringIO), self.assertRaises(SystemExit):
                    gro2_quorum_lab.parse_args(argv + extra)
            args = gro2_quorum_lab.parse_args(argv + ["--soak", "--reserved-append"])
            cluster = gro2_quorum_lab.Cluster.__new__(gro2_quorum_lab.Cluster)
            cluster.clients = [f"http://127.0.0.1:{port}" for port in (1234, 2345, 3456)]
            cluster.cluster, cluster.ids, cluster.election = 17, [12, 13, 14], (14, 8)
            cluster.root, cluster.env, cluster.health = Path(out), {}, mock.Mock()
            with (mock.patch.object(subprocess, "run", return_value=mock.Mock(returncode=1)) as run,
                  mock.patch("sys.stdout", new_callable=io.StringIO)):
                with self.assertRaisesRegex(RuntimeError, "incomplete comparison"):
                    cluster.run(args)
                command = run.call_args.args[0]
                self.assertEqual(command[command.index("--quorum-port")+1], "3456")
                self.assertIn("--require-on-time", command)
                self.assertEqual(command[command.index("--require-rolling-pps")+1], "20")
                cluster.health.side_effect = lambda **kwargs: setattr(cluster, "election", (14, 9))
                with self.assertRaisesRegex(RuntimeError, "election changed"):
                    cluster.run(args)

    def test_tiered_quorum_soak_is_explicit_and_keeps_the_same_gate(self):
        with tempfile.TemporaryDirectory() as out:
            argv = ["--etcd-dir", out, "--build", out, "--output-dir", out]
            with mock.patch("sys.stderr", new_callable=io.StringIO) as errors, self.assertRaises(SystemExit):
                gro2_quorum_lab.parse_args(argv + ["--tiered"])
            self.assertIn("--tiered requires --soak", errors.getvalue())
            # Exercise the lab's actual arguments without starting an etcd member.
            cluster = gro2_quorum_lab.Cluster.__new__(gro2_quorum_lab.Cluster)
            cluster.clients = ["http://127.0.0.1:1234", "http://127.0.0.1:2345", "http://127.0.0.1:3456"]
            cluster.cluster, cluster.ids, cluster.election = 17, [12, 13, 14], (13, 8)
            cluster.root, cluster.env, cluster.health = Path(out), {}, mock.Mock()
            with mock.patch("sys.stderr", new_callable=io.StringIO), self.assertRaises(SystemExit):
                gro2_quorum_lab.parse_args(argv + ["--soak", "--fixed-tip", "--tiered"])
            with mock.patch("sys.stderr", new_callable=io.StringIO), self.assertRaises(SystemExit):
                gro2_quorum_lab.parse_args(argv + ["--soak", "--parallel-history", "--tiered"])
            with mock.patch("sys.stderr", new_callable=io.StringIO), self.assertRaises(SystemExit):
                gro2_quorum_lab.parse_args(argv + ["--soak", "--reserved-append", "--tiered"])
            for extra, expected in ((["--reserved-append"], "packed-varied-reserved"),
                                    (["--parallel-history"], "packed-varied-quorum-readers"),
                                    (["--fixed-tip"], "packed-varied-quorum-tip"),
                                    ([], "packed-varied-quorum"), (["--tiered"], "packed-varied-tiered")):
                args = gro2_quorum_lab.parse_args(argv + ["--soak", *extra])
                with (mock.patch.object(subprocess, "run", return_value=mock.Mock(returncode=1)) as run,
                      mock.patch("sys.stdout", new_callable=io.StringIO) as stdout):
                    self.assertEqual(gro2_quorum_lab.Cluster.run(cluster, args), 1)
                run.assert_called_once()
                logs = [json.loads(row) for row in stdout.getvalue().splitlines()]
                self.assertEqual([(row["phase"], row["member_id"], row["leader"], row["role"])
                                  for row in logs if row["event"] == "soak_endpoint"],
                                 [("start", "12", "13", "follower"), ("end", "12", "13", "follower")])
                command = run.call_args.args[0]
                self.assertIn("--require-on-time", command)
                for key, value in (("--history-format", expected), ("--require-rolling-pps", "20"),
                                   ("--quorum-port", "1234"), ("--quorum-cluster-id", "17"),
                                   ("--output-dir", str(Path(out)/"soak"))):
                    self.assertEqual(command[command.index(key)+1], value)

    def test_checks_long_trial_and_floor_before_launching_either_process(self):
        with tempfile.TemporaryDirectory() as out:
            for duration, minimum in ((1001, 20), (3601, 1), (300, 0), (300, 21)):
                rate = 1 if duration == 3601 else 20
                argv = ["soak", "--binary", sys.executable, "--output-dir", out,
                        "--durations", "1", str(duration), "--rate", str(rate),
                        "--require-rolling-pps", str(minimum)]
                with (
                    self.subTest(duration=duration, minimum=minimum),
                    mock.patch.object(sys, "argv", argv),
                    mock.patch.object(gro2_persistent_soak, "run_trial") as run,
                    mock.patch.object(gro2_persistent_soak, "run_metadata", return_value="test"),
                    mock.patch("sys.stderr", new_callable=io.StringIO),
                ):
                    with self.assertRaises(SystemExit) as error:
                        gro2_persistent_soak.main()
                    self.assertEqual(error.exception.code, 2)
                    run.assert_not_called()

    def test_optional_gate_keeps_both_reports_on_a_missed_deadline(self):
        for strict, completed, status in ((False, [1, 3], 0), (True, [2, 4], 0),
                                          (True, [1, 4], 1), (True, [2, 3], 1)):
            with self.subTest(strict=strict, completed=completed), tempfile.TemporaryDirectory() as out:
                argv = ["soak", "--binary", sys.executable, "--output-dir", out,
                        "--durations", "1", "2", "--rate", "2"]
                if strict:
                    argv.append("--require-on-time")
                reports = [dict(duration_seconds=i, offered_rate_pairs_per_second=2,
                                completed_in_offer_window=count, expected_and_completed_pairs=i*2,
                                rss_first_half_median_bytes=None, rss_second_half_median_bytes=None,
                                route_service_trend="inconclusive")
                           for i, count in enumerate(completed, 1)]
                with (
                    mock.patch.object(sys, "argv", argv),
                    mock.patch.object(gro2_persistent_soak, "run_trial", side_effect=reports),
                    mock.patch.object(gro2_persistent_soak, "run_metadata", return_value="test"),
                    mock.patch("sys.stdout", new_callable=io.StringIO),
                    mock.patch("sys.stderr", new_callable=io.StringIO) as errors,
                ):
                    self.assertEqual(gro2_persistent_soak.main(), status)
                    self.assertEqual(bool(errors.getvalue()), bool(status))
                report = json.loads((Path(out) / "persistent-soak-report.json").read_text())
                self.assertEqual([t["completed_in_offer_window"] for t in report["trials"]],
                                 completed)


class QuorumEndpointTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.argv = ["--etcd-dir", tmp.name, "--build", tmp.name, "--output-dir", tmp.name,
                     "--compare-endpoints"]
        self.cluster = c = gro2_quorum_lab.Cluster.__new__(gro2_quorum_lab.Cluster)
        c.clients = [f"http://127.0.0.1:{port}" for port in (1111, 2222, 3333)]
        c.cluster = c.ids = None
        c.root, c.env = Path(tmp.name), {}
        c.procs = [mock.Mock(**{"poll.return_value": None}) for _ in c.clients]
        self.nodes = [{"Endpoint": url, "Status": {"leader": 13, "raftTerm": 8,
                       "header": {"member_id": 12+i, "cluster_id": 17, "raft_term": 8}}}
                      for i, url in enumerate(c.clients)]
        self.failed = False

        def ctl(urls, command, kind):
            self.assertEqual((urls, command), (c.clients, "endpoint"))
            return SimpleNamespace(returncode=int(self.failed), stderr="unavailable",
                                   stdout=json.dumps(self.nodes[::-1]) if kind == "status" else "")

        c.ctl = mock.Mock(side_effect=ctl)

    def compare(self, launch):
        args = gro2_quorum_lab.parse_args(self.argv + ["--soak", "--tiered", "--durations", "2", "5"])
        with (mock.patch("sys.stdout", new_callable=io.StringIO) as output,
              mock.patch.object(subprocess, "run", side_effect=launch)):
            self.cluster.health()
            code = self.cluster.run(args)
        return code, [json.loads(row) for row in output.getvalue().splitlines()]

    def test_diagnostic_requires_soak(self):
        with mock.patch("sys.stderr", new_callable=io.StringIO) as errors, self.assertRaises(SystemExit):
            gro2_quorum_lab.parse_args(self.argv)
        self.assertIn("--compare-endpoints requires --soak", errors.getvalue())

    def test_faults_include_the_final_ingress_check_on_the_original_endpoint(self):
        args = gro2_quorum_lab.parse_args(self.argv[:-1])
        with (mock.patch("sys.stdout", new_callable=io.StringIO),
              mock.patch.object(self.cluster, "check_outage"),
              mock.patch.object(subprocess, "run") as run):
            self.cluster.health()
            self.assertEqual(self.cluster.run(args), 0)
        self.assertEqual([call.args[0][1:] for call in run.call_args_list],
                         [[probe, "1111", "17"] for probe in ("--delayed-loopback", "--reserve-write",
                             "--reserve-recover", "--quorum-faults",
                             "owner-loop-quorum-fault-before-gateway",
                             "owner-loop-quorum-tip-fault-before-gateway",
                             "owner-loop-quorum-readers-fault-before-gateway",
                             "owner-loop-reserved-fault-before-gateway",
                             "owner-loop-tiered-fault-before-gateway",
                             "owner-loop-quorum-fault-before-ingress-completion",
                             "owner-loop-quorum-tip-fault-before-ingress-completion",
                             "owner-loop-quorum-readers-fault-before-ingress-completion",
                             "owner-loop-reserved-fault-before-ingress-completion",
                             "owner-loop-tiered-fault-before-ingress-completion")])
        self.assertTrue(all(call.kwargs["check"] for call in run.call_args_list))

    def test_same_cluster_abba_uses_distinct_outputs_and_retains_gate_failure(self):
        paths = []

        def launch(cmd, **kwargs):
            arg = lambda flag: cmd[cmd.index(flag)+1]
            path = Path(arg("--output-dir"))
            self.assertEqual(path.parent, self.cluster.root)
            self.assertEqual(path.stat().st_mode & 0o777, 0o700)
            self.assertEqual(list(path.iterdir()), [])
            paths.append(path.name)
            self.assertEqual(arg("--history-format"), "packed-varied-tiered")
            self.assertIn("--require-on-time", cmd)
            self.assertEqual(arg("--require-rolling-pps"), "20")
            self.assertEqual(arg("--quorum-cluster-id"), "17")
            self.assertEqual(arg("--quorum-port"), ("2222", "1111", "1111", "2222")[len(paths)-1])
            miss = len(paths) == 2
            trials = [dict(duration_seconds=d, gro2_quorum_cluster_id="17",
                           gro2_quorum_endpoint="127.0.0.1:"+arg("--quorum-port"),
                           completed_in_offer_window=20*d, rolling_min_1s=19 if miss else 20)
                      for d in (2, 5)]
            (path/"persistent-soak-report.json").write_text(json.dumps(dict(
                trials=trials, require_on_time=True, require_rolling_pps=20)), encoding="utf-8")
            return SimpleNamespace(returncode=int(miss))

        code, logs = self.compare(launch)
        self.assertEqual(code, 1)
        self.assertEqual(paths, ["soak-1-leader", "soak-2-follower", "soak-3-follower", "soak-4-leader"])
        events = [r for r in logs if r["event"] == "soak_endpoint"]
        self.assertEqual([r["phase"] for r in events], ["start", "end"]*4)
        self.assertEqual([r["member_id"] for r in events], ["13"]*2+["12"]*4+["13"]*2)
        self.assertTrue(all(r["leader"] == "13" and r["raft_term"] == "8" for r in events))
        self.assertEqual([r["exit_code"] for r in events[1::2]], [0, 1, 0, 0])

    def test_changed_leader_term_identity_or_failed_probe_stops_without_retry(self):
        for fault in ("leader", "term", "member", "health", "missing-report", "partial-report"):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as out:
                self.cluster.root = Path(out)
                self.failed = False
                for i, node in enumerate(self.nodes):
                    node["Status"].update(leader=13, raftTerm=8,
                        header={"member_id": 12+i, "cluster_id": 17, "raft_term": 8})

                def launch(cmd, **kwargs):
                    if fault == "health":
                        self.failed = True
                    if fault == "member":
                        self.nodes[0]["Status"]["header"]["member_id"] = 19
                    if fault == "partial-report":
                        path = Path(cmd[cmd.index("--output-dir")+1])
                        trial = dict(gro2_quorum_endpoint="127.0.0.1:2222", gro2_quorum_cluster_id="17")
                        rows = [dict(trial, duration_seconds=2, completed_in_offer_window=40, rolling_min_1s=19),
                                dict(trial, duration_seconds=5)]
                        (path/"persistent-soak-report.json").write_text(json.dumps(dict(
                            trials=rows, require_on_time=True, require_rolling_pps=20)), encoding="utf-8")
                    for node in self.nodes:
                        if fault == "leader":
                            node["Status"]["leader"] = 12
                        if fault == "term":
                            node["Status"]["raftTerm"] = node["Status"]["header"]["raft_term"] = 9
                    return SimpleNamespace(returncode=1)

                run = mock.Mock(side_effect=launch)
                with mock.patch.object(gro2_quorum_lab.time, "sleep") as sleep:
                    with self.assertRaisesRegex(RuntimeError, {
                            "health": "unavailable", "member": "identity", "missing-report": "report",
                            "partial-report": "report",
                            }.get(fault, "election")):
                        self.compare(run)
                    sleep.assert_not_called()
                run.assert_called_once()


class HistoryLayersTest(unittest.TestCase):
    def test_quorum_phase_attribution_does_not_add_nested_clocks(self):
        summary = gro2_persistent_soak.quorum_phase_summary
        legacy = dict(gro2_quorum_transactions=22, gro2_quorum_ns=270)
        self.assertIsNone(summary([legacy], True))
        sample = dict(legacy, gro2_observe_calls=18, gro2_observe_ns=180,
                      gro2_prepare_calls=2, gro2_prepare_ns=40,
                      gro2_commit_calls=2, gro2_commit_ns=50,
                      gro2_other_calls=0, gro2_other_ns=0)
        rotated = dict(sample, gro2_other_calls=2, gro2_other_ns=30,
                       gro2_quorum_transactions=24, gro2_quorum_ns=300)
        stats = summary([sample, rotated], True)
        self.assertEqual(stats["observe"]["calls"], 36)
        self.assertEqual(stats["other"]["total_ns"], 30)
        self.assertEqual(stats["commit"]["mean_ns_per_call"], 25)
        self.assertEqual(stats["other"]["p99_ns_per_pair"], 30)
        self.assertIsNone(summary([dict.fromkeys(sample, 0)], False))
        for bad in (legacy, dict(sample, gro2_observe_calls=17),
                    dict(sample, gro2_prepare_ns=42), dict(sample, gro2_other_calls=False),
                    dict(sample, gro2_commit_ns=-1), dict(sample, gro2_prepare_calls=0),
                    dict(sample, gro2_observe_ns=180.0)):
            with self.subTest(bad=bad), self.assertRaises(RuntimeError):
                summary([sample, bad], True)
        with self.assertRaises(RuntimeError):
            summary([sample], False)

    def test_tiered_checks_separate_idle_audits_from_fresh_history_reads(self):
        check = gro2_persistent_soak.validate_archive_reads
        active = dict.fromkeys(gro2_persistent_soak.LAYER_KEYS, 0)
        active.update(gro2_bytes_read=700, gro2_archive_bytes_read=400,
                      gro2_tiered_checks=2, gro2_historical_ready_reads=0,
                      gro2_audit_runs=0, gro2_audit_payload_bytes=0)
        check(active, 100, packed=True, tiered=True, rotations=0)
        audited = dict(active, gro2_audit_runs=2, gro2_audit_payload_bytes=400)
        check(audited, 100, packed=True, tiered=True, rotations=0)
        scanned = dict(active, gro2_archive_compare_bytes=100, gro2_archive_compare_ns=1,
                       gro2_archive_validation_ns=2)
        check(scanned, 100, packed=True, tiered=True, rotations=1)
        check(dict(scanned, gro2_historical_ready_reads=1), 100, packed=True,
              tiered=True, rotations=0)
        old = {k: v for k, v in scanned.items()
               if not k.startswith("gro2_audit") and k != "gro2_tiered_checks"}
        check(old, 100, packed=True, tiered=False, rotations=0)
        check(dict(scanned, gro2_tiered_checks=0), 100, packed=True, tiered=False, rotations=0)
        for row, enabled, rotations in (
                (scanned, True, 0), (audited, True, 1), (dict(active, gro2_historical_ready_reads=1), True, 0),
                (dict(active, gro2_archive_hash_ns=1, gro2_archive_validation_ns=1), True, 0),
                (dict(scanned, gro2_archive_compare_bytes=99), True, 1),
                (dict(audited, gro2_audit_payload_bytes=399), True, 0),
                (dict(audited, gro2_audit_runs=0), True, 0),
                (dict(active, gro2_tiered_checks=0), True, 0), (old, True, 0),
                (dict(active, gro2_tiered_checks=0), False, 0), (scanned, False, 0)):
            with self.subTest(row=row, enabled=enabled, rotations=rotations), self.assertRaises(RuntimeError):
                check(row, 100, packed=True, tiered=enabled, rotations=rotations)
        for key in ("gro2_audit_runs", "gro2_audit_payload_bytes", "gro2_tiered_checks",
                    "gro2_historical_ready_reads"):
            for bad in (None, False, -1, 1.5):
                with self.subTest(key=key, bad=bad), self.assertRaises(RuntimeError):
                    check(dict(active, **{key: bad}), 100, packed=True, tiered=True, rotations=0)

    def test_quorum_requires_positive_transaction_count_for_each_pair(self):
        check = gro2_persistent_soak.validate_quorum_metrics
        check({}, False)
        check({"gro2_quorum_transactions": 0}, False)
        check({"gro2_quorum_transactions": 2}, True)
        with self.assertRaises(RuntimeError):
            check({}, True)
        for enabled in (False, True):
            for value in (None, True, False, -1, 1.5, "1", 0 if enabled else 1):
                with self.subTest(enabled=enabled, value=value), self.assertRaises(RuntimeError):
                    check({"gro2_quorum_transactions": value}, enabled)

    def test_storage_child_requires_positive_request_read_cpu_and_sync_metrics(self):
        check = gro2_persistent_soak.validate_process_metrics
        sample = dict(gro2_process_requests=12, gro2_process_ipc_bytes=2200,
                      gro2_process_cpu_ns=423, gro2_process_read_bytes=900,
                      gro2_bytes_read=600, gro2_archive_bytes_read=300,
                      ready_fsync_ns=30, claim_fsync_ns=37)
        check(sample, True)
        check({}, False)
        check(dict.fromkeys(gro2_persistent_soak.PROCESS_KEYS, 0), False)
        with self.assertRaises(RuntimeError):
            check(sample, False)
        with self.assertRaises(RuntimeError):
            check({"gro2_process_requests": 0}, False)
        with self.assertRaises(RuntimeError):
            check({}, True)
        with self.assertRaises(RuntimeError):
            check(dict(sample, gro2_process_read_bytes=901), True)
        for key in sample:
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                check({k: v for k, v in sample.items() if k != key}, True)
            for value in (True, 0, -1, 1.5):
                with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                    check(dict(sample, **{key: value}), True)

    def test_dependency_observations_cannot_silently_become_zero(self):
        summarize = gro2_persistent_soak.dependency_summary
        row = dict(gro2_plan_value_bytes=32, gro2_plan_misses=1, gro2_token_misses=1,
                   gro2_active_ready_reads=5, gro2_historical_ready_reads=0)
        self.assertEqual(summarize([{}, {}]), {})
        for bad in ({}, dict(row, gro2_plan_value_bytes=48),
                    dict(row, gro2_historical_ready_reads=False),
                    dict(row, gro2_token_misses=2), dict(row, gro2_active_ready_reads=-1)):
            with self.subTest(bad=bad), self.assertRaises(RuntimeError):
                summarize([row, bad])

    def test_process_wall_time_totals_are_nested_per_pair(self):
        summary = gro2_persistent_soak.process_timing_summary
        row = dict(gro2_process_roundtrip_ns=120, gro2_process_service_ns=90,
                   gro2_quorum_ns=30)
        equal = dict.fromkeys(row, 40)
        report = summary([row, equal], True, True)
        self.assertEqual(report["gro2_process_roundtrip_ns_total"], 160)
        self.assertEqual(report["gro2_process_service_ns_total"], 130)
        self.assertEqual(report["gro2_quorum_ns_total"], 70)
        self.assertEqual(report["gro2_process_residual_ns_total"], 30)
        local = dict(row, gro2_quorum_ns=0)
        self.assertEqual(summary([local], True, False)["gro2_quorum_ns_total"], 0)
        self.assertEqual(summary([{}], False, False),
                         summary([dict.fromkeys(row, 0)], False, False))
        # Invalid nesting must fail even if the aggregate would look plausible.
        for bad in (dict(row, gro2_process_service_ns=121),
                    dict(row, gro2_quorum_ns=91), local):
            with self.subTest(bad=bad), self.assertRaises(RuntimeError):
                summary([row, bad], True, True)
        with self.assertRaises(RuntimeError):
            summary([row], True, False)
        with self.assertRaises(RuntimeError):
            summary([local], False, False)

    def test_process_wall_time_requires_complete_integer_samples(self):
        summary = gro2_persistent_soak.process_timing_summary
        for process, quorum in ((True, True), (True, False), (False, False)):
            sample = dict(gro2_process_roundtrip_ns=int(process),
                          gro2_process_service_ns=int(process),
                          gro2_quorum_ns=int(quorum))
            for key in sample:
                with self.subTest(missing=key, process=process, quorum=quorum), \
                        self.assertRaises(RuntimeError):
                    summary([{k: v for k, v in sample.items() if k != key}], process, quorum)
                for value in (True, False, -1, 1.0, None, "1", 1 - sample[key]):
                    with self.subTest(key=key, value=value, process=process, quorum=quorum), \
                            self.assertRaises(RuntimeError):
                        summary([dict(sample, **{key: value})], process, quorum)

    def test_witness_checks_each_pair_and_counts_rotation_syncs(self):
        check = gro2_persistent_soak.validate_witness
        sample = dict(gro2_witness_checks=2, gro2_witness_bytes_read=464,
                      gro2_witness_syncs=2, gro2_bytes_read=1000)
        check(sample, True, 0)
        reserved = dict(sample, gro2_witness_bytes_read=528, gro2_witness_syncs=4)
        check(reserved, True, 0, reserved=True)
        check(dict(reserved, gro2_witness_syncs=5), True, 1, reserved=True)
        for bad in (sample, dict(reserved, gro2_witness_bytes_read=527),
                    dict(reserved, gro2_witness_syncs=3)):
            with self.assertRaises(RuntimeError):
                check(bad, True, 0, reserved=True)
        check(dict(sample, gro2_witness_syncs=3), True, 1)
        check(dict(sample, gro2_witness_syncs=4), True, 2)
        check({}, False, 0)
        check(dict.fromkeys(gro2_persistent_soak.WITNESS_KEYS, 0), False, 1)
        for key in gro2_persistent_soak.WITNESS_KEYS:
            for value in (True, -1, None, 1.5):
                with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                    check(dict(sample, **{key: value}), True, 0)
        for bad in ({}, dict(sample, gro2_witness_checks=0),
                    dict(sample, gro2_witness_bytes_read=463),
                    dict(sample, gro2_bytes_read=463), dict(sample, gro2_witness_syncs=1)):
            with self.subTest(bad=bad), self.assertRaises(RuntimeError):
                check(bad, True, 0)
        with self.assertRaises(RuntimeError):
            check(sample, True, 1)
        with self.assertRaises(RuntimeError):
            check(sample, False, 0)


    def test_worker_rotation_phases_are_disjoint_and_complete(self):
        fields = ["gro2_rotate_" + step + "_ns" for step in
                  ("seal", "release", "recover", "stage", "commit", "bind", "confirm")]
        idle = dict.fromkeys((*fields, *gro2_persistent_soak.MANIFEST_PHASES), 0)
        idle.update(manifest_commits=0, rotations_finished=0, gro2_process_service_ns=25)
        busy = dict(idle, manifest_commits=1, rotations_finished=1, **dict.fromkeys(fields, 3))
        summary = gro2_persistent_soak.manifest_summary
        report = summary([idle, busy])["worker_rotations"]
        self.assertEqual(len(report), 1)
        self.assertEqual(report[0]["measured_ns"], 21)
        self.assertEqual(report[0]["rotations_finished"], 1)
        incomplete = busy.copy()
        del incomplete[fields[-1]]
        for bad in (dict(busy, gro2_process_service_ns=20), incomplete,
                    dict(busy, gro2_rotate_seal_ns=True), dict(busy, gro2_rotate_bind_ns=0),
                    dict(idle, gro2_rotate_stage_ns=1)):
            with self.subTest(bad=bad), self.assertRaises(RuntimeError):
                summary([idle, bad])

    def test_manifest_timing_counts_rotations_not_idle_pairs(self):
        idle = dict.fromkeys(gro2_persistent_soak.MANIFEST_PHASES, 0)
        idle.update(manifest_commits=0, rotations_finished=0)
        busy = dict.fromkeys(gro2_persistent_soak.MANIFEST_PHASES, 12)
        busy.update(manifest_commits=2, rotations_finished=2)
        summary = gro2_persistent_soak.manifest_summary
        self.assertIsNone(summary([idle])["manifest_fsync_ns"]["p50"])
        report = summary([idle, busy])
        self.assertEqual((report["commits"], report["rotating_pairs"]), (2, 1))
        self.assertEqual(report["manifest_fsync_ns"]["p50"], 12)
        for bad in (dict(idle, manifest_fsync_ns=1), dict(busy, manifest_commits=1),
                    dict(busy, manifest_postcheck_ns=-1)):
            with self.assertRaises(RuntimeError):
                summary([bad])

    def test_parallel_archive_time_is_summed_but_hash_is_serial(self):
        sample = dict.fromkeys(gro2_persistent_soak.LAYER_KEYS, 1)
        sample.update(gro2_archive_validation_ns=11, gro2_archive_hash_ns=3,
                      gro2_archive_compare_ns=32)
        validate = gro2_persistent_soak.validate_history_layers
        with self.assertRaises(RuntimeError):
            validate(sample)
        validate(sample, parallel_history=True)
        for bad in (dict(sample, gro2_archive_compare_ns=33),
                    dict(sample, gro2_archive_hash_ns=12, gro2_archive_compare_ns=0,
                         gro2_archive_compare_bytes=0)):
            with self.assertRaises(RuntimeError):
                validate(bad, parallel_history=True)

    def test_required_layers_and_nested_hash(self):
        sample = dict.fromkeys(gro2_persistent_soak.LAYER_KEYS, 1)
        sample["gro2_archive_validation_ns"] = 2
        with self.assertRaises(RuntimeError):
            gro2_persistent_soak.validate_history_layers(dict(sample, gro2_archive_hash_ns=0), 2)
        gro2_persistent_soak.validate_history_layers(sample)
        for key in sample:
            incomplete = sample.copy()
            del incomplete[key]
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                gro2_persistent_soak.validate_history_layers(incomplete)
        for invalid in (-1, True, 2):
            with self.subTest(value=invalid), self.assertRaises(RuntimeError):
                gro2_persistent_soak.validate_history_layers(
                    dict(sample, gro2_archive_hash_ns=invalid))


class ProcessDiskIOTest(unittest.TestCase):
    def test_linux_io_parser_reads_kernel_byte_counters(self):
        self.assertEqual(
            gro2_persistent_soak.parse_linux_process_io(
                "rchar: 100\nwchar: 200\nread_bytes: 4096\nwrite_bytes: 8192\n"
            ),
            (4096, 8192),
        )

    def test_linux_io_parser_rejects_incomplete_counters(self):
        self.assertIsNone(
            gro2_persistent_soak.parse_linux_process_io("read_bytes: 12\n")
        )

    def test_current_process_has_disk_io_counters(self):
        counters = gro2_persistent_soak.process_disk_io_bytes(os.getpid())
        self.assertIsNotNone(counters)
        self.assertEqual(len(counters), 2)
        self.assertTrue(all(isinstance(value, int) and value >= 0
                            for value in counters))


@unittest.skipUnless(os.getenv("GTRADER_GRC2_BENCHMARK_BINARY"),
                     "benchmark fixture binary required")
class ActiveSegmentGeometryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        binary = Path(os.environ["GTRADER_GRC2_BENCHMARK_BINARY"]).resolve()
        probe = subprocess.run([str(binary), "--gro2-soak-crypto"], timeout=10)
        if probe.returncode == 77:
            raise unittest.SkipTest("GRO2 storage requires SHA-256 support")
        probe.check_returncode()

    def test_cli_reports_segment_geometry_and_run_totals(self):
        with tempfile.TemporaryDirectory() as out:
            run = subprocess.run(
                [sys.executable, str(Path(gro2_persistent_soak.__file__)),
                 "--binary", os.environ["GTRADER_GRC2_BENCHMARK_BINARY"],
                 "--output-dir", out, "--durations", "1", "2", "--rate", "3",
                 "--active-segment-frames", "8"],
                capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stderr)
            report = json.loads((Path(out) / "persistent-soak-report.json").read_text())
            trials = report["trials"]
            self.assertEqual([trial["active_segment_frames"] for trial in trials], [8, 8])
            self.assertEqual([trial["archive_segment_frames"] for trial in trials], [1, 1])
            self.assertEqual([trial["rotations_finished"] for trial in trials], [0, 1])
            self.assertEqual([t["manifest_publication"]["commits"] for t in trials], [0, 1])
            self.assertEqual([t["read_slopes"]["read_per_pair"]["count"] for t in trials], [1, 2])
            self.assertEqual(trials[1]["read_slopes"]["archive_per_generation"]["count"], 1)
            for field in gro2_persistent_soak.MANIFEST_PHASES:
                self.assertGreater(trials[1]["manifest_publication"][field]["total"], 0)
            self.assertEqual([trial["gro2_successful_durable_syncs_total"]
                              for trial in trials], [6, 12])
            for trial in trials:
                with self.subTest(duration=trial["duration_seconds"]):
                    rows = [json.loads(line) for line in
                            Path(trial["raw_samples"]).read_text().splitlines()]
                    pair_samples = [row for row in rows if row["type"] == "sample"]
                    self.assertGreater(len(pair_samples), 1)
                    self.assertEqual(trial["first_seeded_route"], 10_000)
                    self.assertEqual(trial["rolling_deficit"]["target_pps"], 3)
                    self.assertLessEqual(trial["rolling_min_1s"], trial["fixed_min_1s"])
                    self.assertEqual(trial["gro2_pread_calls_total"],
                                     sum(row["gro2_pread_calls"] for row in pair_samples))
                    self.assertEqual(trial["gro2_pread_bytes_total"],
                                     sum(row["gro2_bytes_read"] for row in pair_samples))
                    self.assertEqual(trial["gro2_archive_bytes_total"],
                                     sum(row["gro2_archive_bytes_read"] for row in pair_samples))
                    self.assertEqual(trial["gro2_cut_store_bytes_total"],
                                     sum(row["gro2_cut_store_bytes_read"]
                                         for row in pair_samples))
            self.assertGreater(trials[1]["gro2_archive_bytes_total"], 0)
            self.assertGreater(trials[1]["gro2_cut_store_bytes_total"], 0)

    def test_local_witness_worker_reads_whole_prefix_in_larger_blocks(self):
        binary = Path(os.environ["GTRADER_GRC2_BENCHMARK_BINARY"]).resolve()
        with tempfile.TemporaryDirectory() as out:
            trial = gro2_persistent_soak.run_trial(
                binary, Path(out), 1, 2, .1, 512*1024*1024, "fixture", "test",
                active_segment_frames=4096, history_pairs=8192,
                history_format="packed-varied-witness")
            # With no rotation both pairs must still compare the entire
            # immutable prefix on each of the 21 verification passes per pair.
            self.assertEqual(trial["rotations_finished"], 0)
            self.assertEqual(trial["archive_compare_bytes_total"],
                             2 * 21 * trial["packed_bytes_per_copy"])
            self.assertEqual(trial["gro2_successful_durable_syncs_total"], 4)
            # These counters include the independently reread source and
            # small witness/cut reads, not the archive replica. The old
            # 64-frame scratch could never exceed this average request size.
            self.assertGreater(trial["gro2_pread_bytes_total"],
                               trial["gro2_pread_calls_total"] * 64 * 404)

    def test_packed_and_irregular_archive_round_trip(self):
        binary = Path(os.environ["GTRADER_GRC2_BENCHMARK_BINARY"]).resolve()
        sizes = []
        for fmt in ("packed", "packed-varied", "packed-varied-witness", "packed-varied-process"):
            with self.subTest(fmt=fmt), tempfile.TemporaryDirectory() as out:
                trial = gro2_persistent_soak.run_trial(
                    binary, Path(out), 1, 3, .1, 512*1024*1024, "fixture", "test",
                    active_segment_frames=4, history_pairs=128, history_format=fmt)
                self.assertEqual(trial["history_format"], fmt)
                sizes.append(trial["packed_bytes_per_copy"])
                self.assertEqual(trial["rotations_finished"], 1)
                self.assertEqual(trial["archive_segment_frames"], 256)
                self.assertGreaterEqual(trial["archive_compare_bytes_total"],
                                        3*trial["packed_bytes_per_copy"])
                self.assertEqual(trial["gro2_successful_durable_syncs_total"], 6)
                process_backend = fmt == "packed-varied-process"
                witness = process_backend or fmt == "packed-varied-witness"
                self.assertEqual(trial["gro2_witness_enabled"], witness)
                rows = [json.loads(line) for line in Path(trial["raw_samples"]).read_text().splitlines()]
                samples = [row for row in rows if row["type"] == "sample"]
                self.assertEqual([s["scheduled_ns"] for s in samples],
                                 [0, 333_333_333, 666_666_666])
                self.assertTrue(all(s["scheduled_ns"] <= s["started_ns"] <= s["completed_ns"]
                                    and s["completed_ns"] // 1_000_000 == s["elapsed_ms"]
                                    for s in samples))
                self.assertEqual(trial["serial_driver_clock"]["processing"]["total_ns"],
                                 sum(s["completed_ns"] - s["started_ns"] for s in samples))
                self.assertEqual([s["gro2_witness_syncs"] for s in samples],
                                 [2, 2, 3] if witness else [0, 0, 0])
                for key in gro2_persistent_soak.WITNESS_KEYS:
                    self.assertEqual(trial[key + "_total"], sum(s[key] for s in samples))
                    self.assertTrue(all(s[key] > 0 if witness else s[key] == 0 for s in samples))
                self.assertEqual(trial["gro2_process_enabled"], process_backend)
                self.assertEqual(trial["storage_profile"]["ipc_per_pair"]["max"],
                                 max(s["gro2_process_requests"] for s in samples))
                self.assertEqual(trial["storage_profile"]["quorum_per_pair"]["max"], 0)
                for key in ("gro2_process_roundtrip_ns", "gro2_process_service_ns", "gro2_quorum_ns"):
                    self.assertEqual(trial[key + "_total"], sum(s.get(key, 0) for s in samples))
                self.assertEqual(trial["gro2_quorum_ns_total"], 0)
                self.assertEqual(trial["gro2_process_residual_ns_total"],
                                 trial["gro2_process_roundtrip_ns_total"] -
                                 trial["gro2_process_service_ns_total"])
                for key in gro2_persistent_soak.PROCESS_KEYS:
                    self.assertEqual(trial[key + "_total"], sum(s[key] for s in samples))
                    self.assertTrue(all(s[key] > 0 if process_backend else s[key] == 0
                                        for s in samples))
                if process_backend:
                    # The first pair includes bootstrap checks, the third rotates.
                    # A steady pair must not reintroduce redundant retention RPCs.
                    self.assertLessEqual(samples[1]["gro2_process_requests"], 20)
                    # The full segment rejects a new Ready. The next writer
                    # must repeat both negative lookups after rotation.
                    for key in ("gro2_plan_misses", "gro2_token_misses"):
                        self.assertEqual([s[key] for s in samples], [1, 1, 2])
                    self.assertEqual(samples[1]["gro2_archive_compare_bytes"],
                                     21 * trial["packed_bytes_per_copy"])
                    self.assertEqual(trial["gro2_process_read_bytes_total"],
                                     trial["gro2_pread_bytes_total"] + trial["gro2_archive_bytes_total"])
                    self.assertIn("Client-only", trial["process_rss_scope"])
                    self.assertIn("Client-only", trial["process_diskio_counter_scope"])
                    for row in samples:
                        self.assertGreater(row["ready_fsync_ns"], 0)
                        self.assertGreater(row["claim_fsync_ns"], 0)
        self.assertGreater(sizes[1], sizes[0])
        self.assertEqual(sizes[1], sizes[2])
        self.assertEqual(sizes[1], sizes[3])

    def test_plan_index_budget_and_cross_generation_dependencies(self):
        binary = Path(os.environ["GTRADER_GRC2_BENCHMARK_BINARY"]).resolve()
        with tempfile.TemporaryDirectory() as out:
            trial = gro2_persistent_soak.run_trial(
                binary, Path(out), 1, 3, .1, 512*1024*1024, "fixture", "test",
                active_segment_frames=3, history_pairs=128, history_format="packed-varied-process")
            rows = [json.loads(line) for line in Path(trial["raw_samples"]).read_text().splitlines()]
            samples = [row for row in rows if row["type"] == "sample"]
            # A second Ready fills the first segment. Only that pair needs Ready
            # from a previous generation after rotating to commit its Unknown.
            for sample in samples:
                self.assertEqual(sample.get("gro2_plan_misses"), 1)
                self.assertEqual(sample.get("gro2_token_misses"), 1)
                self.assertGreater(sample["gro2_active_ready_reads"], 0)
            self.assertLessEqual(samples[0]["gro2_plan_value_bytes"], 64)
            self.assertEqual(trial.get("gro2_plan_value_bytes"), samples[0]["gro2_plan_value_bytes"])
            self.assertEqual(trial.get("gro2_plan_misses_total"), 3)
            self.assertEqual(trial.get("gro2_token_misses_total"), 3)
            self.assertEqual(trial.get("gro2_historical_ready_reads_total"),
                             samples[1]["gro2_historical_ready_reads"])
            self.assertEqual([s["gro2_historical_ready_reads"] > 0 for s in samples],
                             [False, True, False])

    def test_reads_final_samples_after_child_exit(self):
        binary = Path(os.environ["GTRADER_GRC2_BENCHMARK_BINARY"]).resolve()
        popen = subprocess.Popen

        def exit_before_reading(args, **kwargs):
            child = popen(args, **kwargs)
            if args[0] == str(binary):
                child.wait(timeout=10)
            return child

        with tempfile.TemporaryDirectory() as out, mock.patch.object(
                gro2_persistent_soak.subprocess, "Popen", side_effect=exit_before_reading):
            report = gro2_persistent_soak.run_trial(
                binary, Path(out), 1, 2, 0.1, 512 * 1024 * 1024,
                "test-fixture", "test", active_segment_frames=8)
            self.assertEqual(report["expected_and_completed_pairs"], 2)
            self.assertEqual(report["gro2_successful_durable_syncs_total"], 4)


if __name__ == "__main__":
    unittest.main()
