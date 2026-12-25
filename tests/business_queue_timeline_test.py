import contextlib
import io
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'tools'))
from observe_business_queue import MS, split, summarize, timeline


class QueueTimelineTest(unittest.TestCase):
    def setUp(self):
        self.rows = [
            'stage=AB n=200000 over_1ms=2 max_ns=4000000',
            'queue_clock 5000000 3000000 4100000 2000000',
            'queue_tail 32 1000000 5000000 5010000 2000000 3000000 4000000',
            'queue_tail 33 5011000 6011000 6012000 5000000 5010000 5011000',
        ]

    def test_decomposition(self):
        clock, events = timeline(self.rows)
        self.assertEqual(split(events[0]), (MS, MS, MS, MS))
        self.assertEqual(split(events[1]), (0, 0, 0, MS))
        for a in [0, 1, 2, 3, 4]:
            v = split((32, a*MS, 5*MS, 6*MS, 2*MS, 3*MS, 4*MS))
            self.assertEqual(sum(v), (5-a)*MS)
            self.assertGreaterEqual(min(v), 0)
        self.assertEqual(split((0, 9, MS+9, MS+10, 0, 0, 0)), (0, 0, 0, MS))
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            summarize(clock, events, [(8*MS, 9*MS, MS), (9*MS, 11*MS, 77)])
        self.assertIn('consecutive_runs 1', text.getvalue())
        self.assertIn("'overlap_copy': 1", text.getvalue())
        self.assertIn("'after_both': 1", text.getvalue())
        self.assertIn('(4000000, 6000000, 77)', text.getvalue())

    def test_no_tail(self):
        self.assertEqual(timeline(['stage=AB n=200000 max_ns=999999 over_1ms=0',
                                   'queue_clock 4000 0 0 0'])[1], [])

    def test_incomplete_or_inconsistent(self):
        r = self.rows
        for invalid in [r[1:], r[:-1], r+[r[1]], r[:3]+[r[2]], r[:2]+r[2:][::-1],
                        [r[0].replace('4000000','4000001')]+r[1:],
                        r[:2]+[r[2].replace('3000000','6000000')]+r[3:]]:
            with self.subTest(rows=invalid), self.assertRaises(ValueError):
                timeline(invalid)


if __name__ == '__main__':
    unittest.main()
