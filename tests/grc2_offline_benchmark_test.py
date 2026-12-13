"""Contract tests for the offline GRC2 latency sampler."""

import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True


ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "benchmark_grc2_offline.py"
FIELDS = (
    "projection",
    "grc2_submit",
    "grc2_completion",
    "submit",
    "ready",
    "gateway",
    "gateway_only",
)


def load_tool():
    spec = importlib.util.spec_from_file_location("benchmark_grc2_offline", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class BenchmarkContractTest(unittest.TestCase):
    def test_position_query_samples_require_exact_positive_sample_count(self):
        tool = load_tool()
        lines = "\n".join(
            f"verified_correction_query_sample_ns {value}" for value in range(1, 5)
        )
        self.assertEqual(tool.parse_query_samples(lines, 4), [1, 2, 3, 4])
        for invalid in (
            lines + "\nverified_correction_query_sample_ns 0",
            lines.replace("sample_ns 4", "sample_ns bad"),
        ):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                tool.parse_query_samples(invalid, 4)

    def test_nearest_rank_uses_actual_order_statistics(self):
        tool = load_tool()
        values = list(range(1000, 0, -1))
        self.assertEqual(tool.nearest_rank(values, 0.50), 500)
        self.assertEqual(tool.nearest_rank(values, 0.99), 990)
        self.assertEqual(tool.nearest_rank(values, 0.999), 999)

    def test_parser_requires_one_complete_bounded_sample(self):
        tool = load_tool()
        line = (
            "grc2_route_latency_ns projection=1 grc2_submit=2 "
            "grc2_completion=3 submit=4 ready=5 gateway=8 "
            "gateway_only=7\n"
        )
        self.assertEqual(tool.parse_sample(line),
                         dict(zip(FIELDS, (1, 2, 3, 4, 5, 8, 7))))
        for invalid in (
            line.replace(" gateway_only=7", ""),
            line.replace(" gateway_only=7", " gateway_only=-7"),
            line.replace(" gateway_only=7", " gateway_only=0"),
            line.replace(" gateway_only=7", " gateway_only=9"),
            line + line,
            line.replace(" gateway_only=7", " gateway_only=7 gateway_only=8"),
        ):
            with self.subTest(invalid=invalid):
                with self.assertRaises(ValueError):
                    tool.parse_sample(invalid)

    def test_route_history_sample_matches_requested_history_and_phase_bounds(self):
        tool = load_tool()
        line = (
            "grc2_route_history_ns seed_pairs=500 "
            "ready_submit=2 ready_queue=7 ready_service=4 ready_fsync=1 ready_observe=1 "
            "claim_submit=3 claim_queue=10 claim_service=8 claim_fsync=2 claim_observe=2 "
            "backpressure_submit=1 batch_ack=24\n"
        )
        self.assertEqual(tool.parse_route_history_sample(line, 500), {
            "ready_submit": 2, "ready_queue": 7, "ready_service": 4, "ready_fsync": 1,
            "ready_observe": 1, "claim_submit": 3, "claim_queue": 10,
            "claim_service": 8, "claim_fsync": 2, "claim_observe": 2,
            "backpressure_submit": 1, "batch_ack": 24,
        })
        for invalid in (
            line + line,
            line.replace("seed_pairs=500", "seed_pairs=499"),
            line.replace(" claim_queue=10", ""),
            line.replace("claim_queue=10", "claim_queue=-7"),
            line.replace("claim_queue=10", "claim_queue=4"),
            line.replace("ready_queue=7", "ready_queue=3"),
            line.replace("ready_fsync=1", "ready_fsync=5"),
            line.replace("batch_ack=24", "batch_ack=16"),
            line.replace("batch_ack=24", "batch_ack=0"),
        ):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                tool.parse_route_history_sample(invalid, 500)

    def test_cli_counts_only_successful_measured_runs(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            binary = root / "fixture.py"
            counter = root / "count"
            output = root / "result.json"
            binary.write_text(
                "#!/usr/bin/env python3\n"
                "from pathlib import Path\n"
                "import sys\n"
                f"p=Path({str(counter)!r})\n"
                "n=int(p.read_text()) if p.exists() else 0\n"
                "p.write_text(str(n+1))\n"
                "print('grc2_route_latency_ns projection=1 grc2_submit=2 "
                "grc2_completion=3 submit=4 ready=5 gateway=8 "
                "gateway_only=7', "
                "file=sys.stderr)\n"
            )
            binary.chmod(0o755)
            result = subprocess.run(
                [sys.executable, str(TOOL), "--binary", str(binary),
                 "--warmup", "1", "--runs", "3", "--output", str(output)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(counter.read_text(), "4")
            report = json.loads(output.read_text())
            self.assertEqual(report["schema"],
                             "gtrader-grc2-offline-benchmark-v2")
            self.assertEqual(report["measured_runs"], 3)
            self.assertEqual(report["warmup_runs"], 1)
            self.assertEqual(report["latency_ns"]["gateway"],
                             {"p50": 8, "p99": 8, "p99_9": 8})
            self.assertEqual(report["latency_ns"]["gateway_only"],
                             {"p50": 7, "p99": 7, "p99_9": 7})
            self.assertGreater(report["fixture_runs_per_second"], 0)

    def test_retained_route_sample_checks_geometry_and_distinct_worker_intervals(self):
        tool = load_tool()
        line = (
            "grc2_retained_route_history_ns seed_pairs=256 archive_segment_frames=128 "
            "retained_history_bytes=207656 retained_archive_segments=5 "
            "fixture_maxrss_bytes=1000000 "
            "ready_gro2_pread_calls=2 ready_gro2_bytes=207656 "
            "ready_gro2_archive_validation_ns=10 ready_gro2_archive_hash_ns=3 "
            "ready_gro2_cut_store_verify_ns=1 ready_gro2_archive_compare_bytes=0 ready_gro2_archive_compare_ns=0 "
            "ready_owner_submit=3 "
            "ready_queue=3 ready_service=12 ready_fsync=2 "
            "claim_gro2_pread_calls=4 claim_gro2_bytes=207656 "
            "claim_gro2_archive_validation_ns=20 claim_gro2_archive_hash_ns=6 "
            "claim_gro2_cut_store_verify_ns=2 claim_gro2_archive_compare_bytes=0 claim_gro2_archive_compare_ns=0 "
            "claim_owner_submit=4 "
            "claim_queue=4 claim_service=23 claim_fsync=5 claim_rotation=15 "
            "claim_rotation_seal=3 claim_rotation_recover=10 "
            "claim_rotation_finalize=2\n"
        )
        self.assertEqual(tool.parse_retained_route_history_sample(line, 256, 128), {
            "retained_history_bytes": 207656, "retained_archive_segments": 5,
            "fixture_maxrss_bytes": 1000000,
            "ready_gro2_pread_calls": 2, "ready_gro2_bytes": 207656,
            "ready_gro2_archive_validation_ns": 10,
            "ready_gro2_archive_hash_ns": 3,
            "ready_gro2_cut_store_verify_ns": 1,
            "ready_gro2_archive_compare_bytes": 0, "ready_gro2_archive_compare_ns": 0,
            "claim_gro2_pread_calls": 4, "claim_gro2_bytes": 207656,
            "claim_gro2_archive_validation_ns": 20,
            "claim_gro2_archive_hash_ns": 6,
            "claim_gro2_cut_store_verify_ns": 2,
            "claim_gro2_archive_compare_bytes": 0, "claim_gro2_archive_compare_ns": 0,
            "ready_owner_submit": 3, "claim_owner_submit": 4,
            "ready_queue": 3, "ready_service": 12, "ready_fsync": 2,
            "claim_queue": 4, "claim_service": 23, "claim_fsync": 5,
            "claim_rotation": 15, "claim_rotation_seal": 3,
            "claim_rotation_recover": 10, "claim_rotation_finalize": 2,
        })
        for layout, omitted in (
            ("v5-rotation", ("archive_validation_ns", "archive_hash_ns", "cut_store_verify_ns")),
            ("v6", ()),
            ("v5-cost", ("rotation_seal", "rotation_recover", "rotation_finalize")),
        ):
            omitted += ("compare_bytes", "compare_ns")
            legacy = " ".join(word for word in line.split()
                              if not word.split("=")[0].endswith(omitted))
            actual, sample = tool.parse_archived_retained_sample(legacy, 256, 128)
            self.assertEqual(actual, layout)
            self.assertEqual(sample, {k: v for k, v in
                tool.parse_retained_route_history_sample(line, 256, 128).items()
                if not k.endswith(omitted)})
            with self.assertRaises(ValueError):
                tool.parse_retained_route_history_sample(legacy, 256, 128)
        for invalid in (
            line.replace("compare_bytes=0", "compare_bytes=1").replace("compare_ns=0", "compare_ns=1"),
            line.replace("compare_bytes=0", "compare_bytes=415312").replace("compare_ns=0", "compare_ns=1"),
            line.replace("ready_gro2_archive_hash_ns=3", "ready_gro2_archive_hash_ns=11"),
            line + line,
            line.replace("seed_pairs=256", "seed_pairs=255"),
            line.replace("archive_segment_frames=128", "archive_segment_frames=64"),
            line.replace("retained_archive_segments=5", "retained_archive_segments=4"),
            line.replace("retained_history_bytes=207656", "retained_history_bytes=207655"),
            line.replace("fixture_maxrss_bytes=1000000", "fixture_maxrss_bytes=0"),
            line.replace("ready_gro2_bytes=207656", "ready_gro2_bytes=0"),
            line.replace("ready_gro2_archive_hash_ns=3", "ready_gro2_archive_hash_ns=0"),
            line.replace("claim_gro2_pread_calls=4", "claim_gro2_pread_calls=0"),
            line.replace("ready_owner_submit=3", "ready_owner_submit=0"),
            line.replace("ready_fsync=2", "ready_fsync=13"),
            line.replace("claim_rotation=15", "claim_rotation=0"),
            line.replace("claim_rotation=15", "claim_rotation=19"),
            line.replace("claim_rotation_seal=3", "claim_rotation_seal=0"),
            line.replace("claim_rotation_recover=10", "claim_rotation_recover=9"),
        ):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                tool.parse_retained_route_history_sample(invalid, 256, 128)

    def test_risk_samples_require_all_named_phases_once(self):
        tool = load_tool()
        line = (
            "grc2_risk_latency_ns live_cancel_enqueue=12\n"
            "grc2_risk_latency_ns live_cancel_submit=300\n"
            "grc2_risk_latency_ns live_cancel_apply=19\n"
        )
        self.assertEqual(tool.parse_risk_sample(line, "cancel"), {
            "live_cancel_enqueue": 12, "live_cancel_submit": 300,
            "live_cancel_apply": 19,
        })
        for invalid in (
            line + line,
            line.replace("live_cancel_apply", "live_cancel_query"),
            line.replace("live_cancel_submit=300", "live_cancel_submit=8"),
            line.replace("live_cancel_apply=19", "live_cancel_apply=-19"),
        ):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                tool.parse_risk_sample(invalid, "cancel")

    def test_cli_rejects_failed_child_without_publishing_report(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            binary = root / "failed.py"
            output = root / "result.json"
            binary.write_text("#!/usr/bin/env python3\nraise SystemExit(7)\n")
            binary.chmod(0o755)
            result = subprocess.run(
                [sys.executable, str(TOOL), "--binary", str(binary),
                 "--warmup", "0", "--runs", "2", "--output", str(output)],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(output.exists())

    def test_cli_preserves_report_created_during_sampling(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            binary = root / "racing.py"
            output = root / "result.json"
            binary.write_text(
                "#!/usr/bin/env python3\n"
                "from pathlib import Path\n"
                "import sys\n"
                f"Path({str(output)!r}).write_text('other writer')\n"
                "print('grc2_route_latency_ns projection=1 grc2_submit=2 "
                "grc2_completion=3 submit=4 ready=5 gateway=8 "
                "gateway_only=7', "
                "file=sys.stderr)\n"
            )
            binary.chmod(0o755)
            result = subprocess.run(
                [sys.executable, str(TOOL), "--binary", str(binary),
                 "--warmup", "0", "--runs", "1", "--output", str(output)],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(output.read_text(), "other writer")
            self.assertEqual(list(root.glob(".*.tmp")), [])

    @unittest.skipUnless(os.getenv("GTRADER_GRC2_BENCHMARK_BINARY"),
                         "real fixture binary not supplied")
    def test_real_fixture_emits_all_measured_phases(self):
        tool = load_tool()
        result = subprocess.run(
            [os.environ["GTRADER_GRC2_BENCHMARK_BINARY"]],
            env={**os.environ, "GTRADER_GRC2_LATENCY_REPORT": "1"},
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        sample = tool.parse_sample(result.stderr)
        self.assertEqual(set(sample), set(FIELDS))
        self.assertGreater(sample["gateway_only"], 0)
        self.assertLessEqual(sample["gateway_only"], sample["gateway"])


    @unittest.skipUnless(os.getenv("GTRADER_GRC2_BENCHMARK_BINARY"),
                         "real fixture binary not supplied")
    def test_real_route_history_report_uses_full_recovered_seed(self):
        with tempfile.TemporaryDirectory() as temp:
            output = Path(temp) / "result.json"
            result = subprocess.run(
                [sys.executable, str(TOOL), "--binary",
                 os.environ["GTRADER_GRC2_BENCHMARK_BINARY"],
                 "--scenario", "route-history", "--history-pairs", "256",
                 "--warmup", "0", "--runs", "2", "--output", str(output)],
                capture_output=True, text=True, check=False, timeout=30,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(output.read_text())
            self.assertEqual(report["schema"], "gtrader-grc2-route-history-benchmark-v1")
            self.assertEqual(report["history_pairs"], 256)
            self.assertEqual(report["seed_frames"], 512)
            self.assertEqual(report["request_slots"], 2)
            self.assertEqual(report["completion_slots"], 1)
            self.assertEqual(report["measured_runs"], 2)
            self.assertGreater(report["ack_window_equivalent_pairs_per_second"], 0)
            for sample in report["samples_ns"]:
                self.assertGreater(sample["ready_service"], 0)
                self.assertGreater(sample["ready_fsync"], 0)
                self.assertGreater(sample["claim_fsync"], 0)
                self.assertGreaterEqual(sample["claim_queue"], sample["ready_service"])

    @unittest.skipUnless(os.getenv("GTRADER_GRC2_BENCHMARK_BINARY"),
                         "real fixture binary not supplied")
    def test_real_retained_route_history_report_measures_worker_rotation(self):
        tool = load_tool()
        report = tool.create_report(
            Path(os.environ["GTRADER_GRC2_BENCHMARK_BINARY"]), 0, 2,
            scenario="route-retained-history", history_pairs=256,
            archive_segment_frames=128,
        )
        self.assertEqual(report["schema"], "gtrader-grc2-retained-route-history-benchmark-v7")
        self.assertEqual(report["archived_frames"], 514)
        self.assertEqual(report["archive_segment_frames"], 128)
        self.assertEqual(report["active_segment_frames"], 4)
        self.assertEqual(report["temporary_directory"], "/tmp")
        self.assertEqual(report["measured_runs"], 2)
        self.assertGreater(report["worker_service_equivalent_pairs_per_second"], 0)
        self.assertIn("fixture_maxrss_bytes", report["metrics"])
        for field in (
                "ready_gro2_archive_validation_ns", "ready_gro2_archive_hash_ns",
                "ready_gro2_cut_store_verify_ns", "claim_gro2_archive_validation_ns",
                "claim_gro2_archive_hash_ns", "claim_gro2_cut_store_verify_ns"):
            self.assertIn(field, report["metrics"])
        self.assertNotIn("fixture_maxrss_bytes", report["latency_ns"])
        for sample in report["samples"]:
            self.assertGreater(sample["claim_rotation"], 0)
            self.assertEqual(sample["claim_rotation"], sum(
                sample[field] for field in (
                    "claim_rotation_seal", "claim_rotation_recover", "claim_rotation_finalize"
                )
            ))
            self.assertLessEqual(sample["claim_rotation"] + sample["claim_fsync"],
                                 sample["claim_service"])
            self.assertGreater(sample["fixture_maxrss_bytes"], 0)
            for field in (
                    "ready_gro2_archive_validation_ns", "ready_gro2_archive_compare_ns",
                    "ready_gro2_cut_store_verify_ns", "claim_gro2_archive_validation_ns",
                    "claim_gro2_archive_compare_ns", "claim_gro2_cut_store_verify_ns"):
                self.assertGreater(sample[field], 0)


if __name__ == "__main__":
    unittest.main()
