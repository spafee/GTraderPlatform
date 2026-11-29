"""Checks that the SPSC sampler rejects missing or malformed fixture evidence."""

import importlib.util
import json
from pathlib import Path
import sys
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
            "allocations": 0,
        })
        self.assertEqual(tool.parse_sample(line, "bridge", 2)["transport_ns"], 42)
        claim = json.dumps({
            "scenario": "grc1_claim", "capacity": 1, "iterations": 1,
            "transport_ns": 80, "durable_ns": 60, "gateway_ns": 20,
            "allocations": None,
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


if __name__ == "__main__":
    unittest.main()
