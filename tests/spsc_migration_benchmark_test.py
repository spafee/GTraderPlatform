"""Checks that the SPSC sampler rejects missing or malformed fixture evidence."""

import importlib.util
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
TOOL = Path(__file__).resolve().parents[1] / "tools" / "benchmark_spsc_migration.py"


def load_tool():
    spec = importlib.util.spec_from_file_location("benchmark_spsc_migration", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class SampleContractTest(unittest.TestCase):
    def test_requires_complete_nonnegative_real_fixture_sample(self):
        tool = load_tool()
        line = json.dumps({
            "scenario": "bridge", "capacity": 2, "iterations": 1,
            "transport_ns": 42, "durable_ns": 0, "gateway_ns": 0,
            "gateway_side_ns": 0,
            "allocations": 0, "publish_ns": 17, "take_apply_ns": 25,
            "batch_elapsed_ns": 50,
        })
        self.assertEqual(tool.parse_sample(line, "bridge", 2)["transport_ns"], 42)
        claim = json.dumps({
            "scenario": "grc1_claim", "capacity": 1, "iterations": 1,
            "transport_ns": 80, "durable_ns": 60, "gateway_ns": 20,
            "gateway_side_ns": 7,
            "allocations": None, "publish_ns": None,
            "take_apply_ns": None, "batch_elapsed_ns": None,
        })
        self.assertIsNone(tool.parse_sample(claim, "grc1_claim", 1)["allocations"])
        for invalid in (
            "", "{}", line + "\n" + line,
            line.replace('"transport_ns": 42', '"transport_ns": -1'),
            line.replace('"capacity": 2', '"capacity": 3'),
            line.replace('"scenario": "bridge"', '"scenario": "grc1_claim"'),
        ):
            with self.subTest(invalid=invalid):
                with self.assertRaises(ValueError):
                    tool.parse_sample(invalid, "bridge", 2)

    def test_nearest_rank_uses_observed_values(self):
        tool = load_tool()
        self.assertEqual(tool.nearest_rank([9, 1, 5, 3], 0.5), 3)
        self.assertEqual(tool.nearest_rank([9, 1, 5, 3], 0.99), 9)

    def test_report_identifies_measured_fixture_binary(self):
        tool = load_tool()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            launcher = root / "gtrader_spsc_migration_benchmark"
            fixture = root / "gtrader_owned_ingress_bridge_v1_test"
            fixture.write_bytes(b"first wrapper revision")
            launcher.write_text(
                "#!/usr/bin/env python3\n"
                "print('{\"scenario\":\"bridge\",\"capacity\":2,\"iterations\":1,"
                "\"transport_ns\":42,\"durable_ns\":0,\"gateway_ns\":0,"
                "\"gateway_side_ns\":0,"
                "\"allocations\":0,\"publish_ns\":17,\"take_apply_ns\":25,"
                "\"batch_elapsed_ns\":50}')\n"
            )
            launcher.chmod(0o755)
            report = tool.create_report(launcher, "bridge", 2, 1, 0, 1)
            self.assertEqual(report["fixture_binary_sha256"],
                             hashlib.sha256(fixture.read_bytes()).hexdigest())
            self.assertEqual(report["latency_ns"]["publish_ns"]["p50"], 17)
            self.assertEqual(report["latency_ns"]["take_apply_ns"]["p50"], 25)
            self.assertGreater(report["batch_operations_per_second"]["p50"], 0)


if __name__ == "__main__":
    unittest.main()
