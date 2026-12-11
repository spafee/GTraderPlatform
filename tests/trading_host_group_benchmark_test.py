"""Verify fixed-workload reports from the hosted Strategy and Execution fixture."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))


def fixture_payload():
    def metrics(partition, count, gap):
        return dict(partition=partition, accepted=count, elapsed_ns=100,
                    dispatch_wait_ns=[1] * count, completion_ns=[2] * count,
                    max_visit_gap_rounds=gap, command_queue_high_water=2,
                    producer_backpressure=0, owner_backpressure_visits=1)

    return dict(group_window_start_ns=100, group_window_end_ns=300,
                group_elapsed_ns=200, execution_pause_ns=100, execution_fill_lots=4,
                strategy_completed_while_paused=72,
                strategy_overlapping_execution=[64, 8],
                partitions=[metrics(7, 2, 1), metrics(8, 64, 2), metrics(9, 8, 2)])


class HostGroupBenchmarkTest(unittest.TestCase):
    def test_parser_requires_two_partition_keys_and_overlapping_owner_windows(self):
        from benchmark_trading_host_group import parse_parallel_execution_trial

        payload = dict(
            group_window_start_ns=100,
            group_window_end_ns=500,
            execution_window_overlap_ns=100,
            parallel_command_interval_overlaps=10,
            owners=2,
            partitions=[
                dict(partition=7, accepted=64, owner_thread_token=101,
                     window_start_ns=100, window_end_ns=400),
                dict(partition=10, accepted=64, owner_thread_token=202,
                     window_start_ns=300, window_end_ns=500),
            ],
        )
        self.assertEqual(parse_parallel_execution_trial(json.dumps(payload)), payload)
        for mutate in (
            lambda data: data.update(execution_window_overlap_ns=0),
            lambda data: data.update(parallel_command_interval_overlaps=0),
            lambda data: data.update(parallel_command_interval_overlaps=4097),
            lambda data: data["partitions"][1].update(partition=7),
            lambda data: data["partitions"][1].update(owner_thread_token=101),
            lambda data: data["partitions"][0].update(window_end_ns=299),
            lambda data: data["partitions"][0].update(accepted=0),
            lambda data: data.update(owners=1),
        ):
            invalid = json.loads(json.dumps(payload))
            mutate(invalid)
            with self.subTest(mutate=mutate), self.assertRaises(ValueError):
                parse_parallel_execution_trial(json.dumps(invalid))

    def test_parallel_execution_trials_require_measured_overlapping_windows(self):
        from benchmark_trading_host_group import validate_parallel_execution_trials

        lanes = [dict(group_window_start_ns=100, group_window_end_ns=300),
                 dict(group_window_start_ns=200, group_window_end_ns=400)]
        self.assertEqual(validate_parallel_execution_trials(lanes), 100)
        with self.assertRaises(ValueError):
            validate_parallel_execution_trials([
                dict(group_window_start_ns=100, group_window_end_ns=200),
                dict(group_window_start_ns=200, group_window_end_ns=300)])

    def test_parser_rejects_missing_or_inconsistent_evidence(self):
        from benchmark_trading_host_group import parse_trial

        valid = fixture_payload()
        self.assertEqual(parse_trial(json.dumps(valid), True), valid)
        for change in (
            lambda data: data.update(strategy_completed_while_paused=71),
            lambda data: data.update(execution_fill_lots=0),
            lambda data: data.update(execution_fill_lots=4.0),
            lambda data: data.update(strategy_completed_while_paused=72.0),
            lambda data: data.update(execution_pause_ns=99),
            lambda data: data.update(strategy_overlapping_execution=[63, 8]),
            lambda data: data["partitions"][0]["dispatch_wait_ns"].append(3),
            lambda data: data["partitions"][1]["completion_ns"].__setitem__(0, 0),
            lambda data: data["partitions"][1].update(command_queue_high_water=3),
            lambda data: data["partitions"][1].update(max_visit_gap_rounds=3),
            lambda data: data["partitions"][0].update(accepted=2.0),
            lambda data: data["partitions"][0].update(elapsed_ns=1 << 63),
            lambda data: data.update(group_elapsed_ns=99),
            lambda data: data.update(group_window_end_ns=301),
            lambda data: data["partitions"][2].update(partition=8),
            lambda data: data["partitions"].pop(),
        ):
            with self.subTest(change=change):
                invalid = fixture_payload()
                change(invalid)
                with self.assertRaises(ValueError):
                    parse_trial(json.dumps(invalid), True)

    def test_summary_compares_partitions_in_one_group_window(self):
        from benchmark_trading_host_group import summarize

        execution, hot, cold = summarize([fixture_payload()])
        self.assertEqual(execution["completions_per_second"], 10_000_000)
        self.assertEqual(execution["active_window_completions_per_second"], 20_000_000)
        self.assertEqual(hot["commands_overlapping_execution"], 64)
        self.assertEqual(cold["post_dispatch_ns"], {"p50": 1, "p99": 1, "p99_9": 1, "max": 1})

    def test_summary_counts_parallel_lanes_over_their_shared_window(self):
        from benchmark_trading_host_group import summarize

        first, second = fixture_payload(), fixture_payload()
        second.update(group_window_start_ns=200, group_window_end_ns=400)
        execution, hot, _ = summarize([dict(lanes=[first, second],
                                             execution_window_overlap_ns=100)])
        self.assertEqual(execution["completions"], 4)
        self.assertEqual(execution["completions_per_second"], 4 * 1e9 / 300)
        self.assertEqual(hot["completions"], 128)

    @unittest.skipUnless(os.environ.get("GTRADER_HOST_GROUP_BINARY"), "fixture binary required")
    def test_cli_checks_real_paired_load(self):
        from benchmark_trading_host_group import __file__ as tool

        binary = os.environ["GTRADER_HOST_GROUP_BINARY"]
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "group.json"
            command = [sys.executable, "-B", tool, "--binary", binary, "--warmup", "0",
                       "--runs", "2", "--execution-lanes", "2",
                       "--source-revision", "fixture-test",
                       "--compiler", "test-compiler", "--build-type", "test-mode",
                       "--cpu-model", "test-cpu", "--filesystem", "test-filesystem",
                       "--output", str(output)]
            result = subprocess.run(command, capture_output=True, text=True, timeout=45)
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(output.read_text())
            self.assertEqual(report["schema"], "gtrader-trading-host-group-load-v2")
            self.assertEqual(report["independent_execution_lanes"], 2)
            self.assertEqual(report["source_revision"], "fixture-test")
            self.assertEqual(report["build"], {"compiler": "test-compiler", "type": "test-mode"})
            self.assertEqual(report["host"]["cpu_model"], "test-cpu")
            self.assertEqual(report["fixture_filesystem"], "test-filesystem")
            for condition in ("baseline", "paused"):
                data = report["conditions"][condition]
                self.assertEqual(len(data["trials"]), 2)
                self.assertEqual([part["completions"] for part in data["partitions"]], [8, 256, 32])
                for part in data["partitions"]:
                    self.assertGreater(part["completions_per_second"], 0)
                    latency = part["completion_ns"]
                    self.assertLessEqual(latency["p50"], latency["p99"])
                    self.assertLessEqual(latency["p99"], latency["p99_9"])
            for trial in report["conditions"]["paused"]["trials"]:
                self.assertGreater(trial["execution_window_overlap_ns"], 0)
                self.assertEqual(len(trial["lanes"]), 2)
                for lane in trial["lanes"]:
                    self.assertGreater(lane["execution_pause_ns"], 0)
                    self.assertEqual(lane["strategy_completed_while_paused"], 72)
                    self.assertEqual(lane["strategy_overlapping_execution"], [64, 8])
            saved = output.read_bytes()
            self.assertNotEqual(subprocess.run(command, capture_output=True, timeout=5).returncode, 0)
            self.assertEqual(output.read_bytes(), saved)

    @unittest.skipUnless(os.environ.get("GTRADER_HOST_GROUP_BINARY"), "fixture binary required")
    def test_cli_measures_two_execution_partitions_in_one_host_group(self):
        from benchmark_trading_host_group import __file__ as tool

        binary = os.environ["GTRADER_HOST_GROUP_BINARY"]
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "parallel-execution.json"
            result = subprocess.run(
                [sys.executable, "-B", tool, "--binary", binary, "--warmup", "1",
                 "--runs", "2", "--parallel-execution-partitions",
                 "--source-revision", "fixture-test", "--output", str(output)],
                capture_output=True, text=True, timeout=45)
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(output.read_text())
            self.assertEqual(report["schema"],
                             "gtrader-trading-host-group-parallel-execution-v1")
            self.assertEqual(report["owners"], 2)
            self.assertEqual([part["partition"] for part in report["partitions"]], [7, 10])
            self.assertEqual([part["completions"] for part in report["partitions"]], [128, 128])
            self.assertTrue(all(part["completions_per_second"] > 0
                                for part in report["partitions"]))
            self.assertEqual(len(report["trials"]), 2)
            self.assertTrue(all(trial["execution_window_overlap_ns"] > 0
                                for trial in report["trials"]))
            self.assertTrue(all(trial["parallel_command_interval_overlaps"] > 0
                                for trial in report["trials"]))
            self.assertTrue(all(part["owner_thread_token"] !=
                                trial["partitions"][1 - index]["owner_thread_token"]
                                for trial in report["trials"]
                                for index, part in enumerate(trial["partitions"])))


if __name__ == "__main__":
    unittest.main()
