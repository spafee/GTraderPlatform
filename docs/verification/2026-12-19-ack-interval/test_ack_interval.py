"""Regressions for the offline ACK diagnostic, reusing the sidecar parser fixture."""
import csv
import gzip
import io
from pathlib import Path
import sys
import tempfile
import unittest

import ack_interval

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tests"))
from sidecar_sync_parser_test import tail


class AckIntervalTest(unittest.TestCase):
    def parse(self, rows, compressed=False):
        data = io.StringIO(newline="")
        csv.writer(data).writerows(rows)
        payload = data.getvalue().encode("ascii")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / ("sample.csv.gz" if compressed else "sample.csv")
            path.write_bytes(gzip.compress(payload) if compressed else payload)
            return ack_interval.audit(path)

    def test_hidden_tail_and_writer_gap(self):
        result = self.parse(tail())
        self.assertEqual(result["sampled"]["interval_ns"], 125000)
        self.assertEqual(result["sampled"]["ticks"], [1, 2])
        self.assertEqual(result["unseen_at_last_tick"], 1)
        self.assertEqual(result["join_after_last_tick_ns"], 100_000_020)
        gap = result["writer"]
        self.assertEqual(gap["interval_ns"], 100_000_050)
        self.assertEqual(gap["between_batches_ns"], 0)
        self.assertEqual(gap["batch"]["number"], 513)
        self.assertEqual(gap["batch"]["injected_ns"], 100_000_000)
        self.assertEqual(sum(gap["batch"]["parts_ns"].values()), gap["batch"]["duration_ns"])

    def test_skipped_observation_spans_two_batches(self):
        rows = tail()
        rows[4] = rows[4]._replace(delivered=2, pending=2, oldest_ns=100, ack_before=2, ack_after=2)
        check = self.parse(rows)["sampled"]
        self.assertEqual(check["ticks"], [1, 3])
        self.assertEqual(check["interval_ns"], 250000)
        self.assertEqual(check["max_poll_interval_ns"], 125000)
        self.assertEqual(check["batch_range"], [2, 3])
        self.assertEqual(check["longest_batch"]["number"], 2)

    def test_partial_acks_on_both_sides(self):
        rows = tail()
        for i in (3, 4):
            phase = rows[i].ack_before - 1
            rows[i] = rows[i]._replace(delivered=phase, pending=1, oldest_ns=100,
                                      ack_before=phase, ack_after=phase)
        check = self.parse(rows)["sampled"]
        self.assertEqual(check["delivered"], [1, 3])
        self.assertEqual(check["phase_bounds"], [[1, 1], [3, 3]])
        self.assertEqual(check["batch_range"], [1, 2])
        self.assertTrue(check["partial_start"] and check["partial_end"])

    def test_not_enough_observations(self):
        self.assertIsNone(ack_interval.sampled_interval(tail()[3:4], [], {}))

    def test_same_csv_in_both_encodings(self):
        raw, packed = self.parse(tail()), self.parse(tail(), compressed=True)
        self.assertNotEqual(raw.pop("file_sha256"), packed.pop("file_sha256"))
        self.assertEqual(raw, packed)

    def test_original_validation_cannot_be_bypassed(self):
        rows = tail()
        rows[3] = rows[3]._replace(ack_after=0)
        with self.assertRaises(ValueError):
            self.parse(rows)
        with self.assertRaises(ValueError):
            self.parse(tail()[:-1])


if __name__ == "__main__":
    unittest.main()
