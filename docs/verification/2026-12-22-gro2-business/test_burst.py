"""Boundary controls for the paced fixture, without any trading process."""
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-18-steady-sidecar"))
from verify import burst_delivery


class BurstDelivery(unittest.TestCase):
    def test_half_open_window_and_refusals(self):
        rows = [SimpleNamespace(accepted=100)] * 12000
        rows.extend(SimpleNamespace(due_ns=i*10, start_ns=i*10, done_ns=i*10+1,
                                    accepted=100+i) for i in range(4000))
        result = burst_delivery(rows)
        self.assertEqual((result["finished"], result["accepted_finished"]), (4000, 3999))
        rows[-2].done_ns = rows[-1].start_ns = 40000
        rows[-1].done_ns = 40001
        self.assertEqual(burst_delivery(rows), dict(
            window_ns=40000, planned=4000, started=3999, finished=3998,
            accepted_finished=3997, not_started=1, in_progress=1,
            last_finish_after_window_ns=1))
        for r in rows[12000:]:
            r.start_ns += 50000
            r.done_ns += 50000
        result = burst_delivery(rows)
        self.assertEqual((result["not_started"], result["accepted_finished"]), (4000, 0))


if __name__ == "__main__":
    unittest.main()
