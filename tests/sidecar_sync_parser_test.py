import csv
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from verify_sidecar_sync_v1 import Batch, Meta, Tick, admission, verify

PROGRAM = (sys.argv.pop() if __name__ == "__main__" and len(sys.argv) == 2
           and not sys.argv[1].startswith("-") else None)


def tail():
    """One pair per batch except the final fill, which syncs separately."""
    ticks, batches = [], []
    for i in range(1, 513):
        due = (i-1)*125000
        start = due+100
        pause = 100_000_000 if i == 512 else 0
        if pause:
            batches.append(Batch(1023, 1023, start+20, start+25, start+35,
                                 start+45, start+55, start+60))
            data = start+90+pause
            batches.append(Batch(1024, 1024, start+60, start+70, start+80, data, data+10, data+20))
        else:
            data = start+60
            batches.append(Batch(2*i-1, 2*i, start+30, start+40, start+50, data, data+10, data+20))
        pending = 1 if pause else 0
        ticks.append(Tick(i, due, start, start+100, i, 2*i-pending, pending, 4, 4094,
                          100 if pending else 0, start+20, start+30, start+75,
                          2*i-2, 2*i-2, 2*i, 2*i))
    meta = Meta("tail", 125000, data-pause, data, 4099, 4095, 1024, len(batches), 1024,
                324+1024*236, data+20, data+30)
    return [Meta._fields, meta, Tick._fields, *ticks, Batch._fields, *batches]


def stalled(orders, early_resume=False):
    """ACK the first 32 facts just after the last fill, then stall until drain."""
    ticks, batches = [], []
    for i in range(1, 48001):
        new = i <= orders or (early_resume and i == orders+2)
        accepted = min(i, orders) + int(early_resume and i >= orders+2)
        due = (i-1)*125000
        phase = 2 if i > orders else 0
        delivered = 32 if i >= orders else 0
        pending = 2*accepted-delivered
        free = 4099-2*accepted-3*new+16*phase
        ticks.append(Tick(i, due, due, due+100, accepted, delivered, pending, 4*new,
                          free, due+100-delivered//2*125000, due+20,
                          due+30 if new else 0, due+40 if new else 0,
                          phase, phase, 2 if delivered else 0, 2 if delivered else 0))
    facts = 2*accepted
    for first in range(1, facts+1, 32):
        start = (orders-1)*125000+50 if first == 1 else 6_000_000_000+first
        batches.append(Batch(first, min(first+31, facts), *(start+i for i in range(6))))
    end = batches[-1].end_ns
    meta = Meta("normal", 125000, 0, 0, 4099, 4095, 1024, len(batches), facts,
                324+facts*236, end, end+10)
    return [Meta._fields, meta, Tick._fields, *ticks, Batch._fields, *batches]


class SyncTest(unittest.TestCase):
    @unittest.skipUnless(PROGRAM and sys.platform.startswith("linux"), "Linux sync probe")
    def test_real_final_batch(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "real.csv"
            with path.open("wb") as output:
                subprocess.run([PROGRAM, "--sync-trace", "tail", "4095", "125000"],
                               check=True, stdout=output, timeout=20)
            result = verify(path)
            self.assertEqual(result["verified_facts"], 1024)
            self.assertEqual(result["head_sync_ns"]["count"], result["syncs"])
            self.assertEqual(result["data_sync_ns"]["count"], result["syncs"])
            self.assertGreaterEqual(result["batch_ns"]["max"], 100_000_000)

    def parse(self, rows):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "flow.csv"
            with path.open("w", newline="") as output:
                csv.writer(output).writerows(rows)
            return verify(path)

    def test_resume_requires_an_actual_new_order(self):
        ticks = tail()[3:9]
        for i, (accepted, pending) in enumerate([(1, 2), (1, 2), (1, 1), (2, 3), (2, 2), (2, 1)]):
            ticks[i] = ticks[i]._replace(accepted=accepted, pending=pending)
        self.assertEqual(admission(ticks[:3], 1, 2),
                         dict(episodes=1, longest_skipped=2, max_resume_ns=None, trailing_skipped=2))
        self.assertEqual(admission(ticks, 1, 2),
                         dict(episodes=2, longest_skipped=2, max_resume_ns=250020, trailing_skipped=2))
        with self.assertRaisesRegex(ValueError, "tick 4"):
            admission(ticks[:3]+[ticks[3]._replace(accepted=1)], 1, 2)

    def test_skip_needs_a_possible_high_water_crossing(self):
        with self.assertRaisesRegex(ValueError, "high water at tick 2048"):
            self.parse(stalled(2047))
        # 4096 at publication, then 4064 at sampling. The latch is valid.
        result = self.parse(stalled(2048))
        self.assertLess(result["max_pending"], 4095)
        self.assertEqual(result["admission"]["trailing_skipped"], 48000-2048)

    def test_resume_requires_possible_low_water(self):
        with self.assertRaisesRegex(ValueError, "resume above low water at tick 2050"):
            self.parse(stalled(2048, early_resume=True))

    def test_resume_cannot_reuse_the_previous_high_water(self):
        ticks = stalled(2048, early_resume=True)[3:3+2051]
        for i in (2047, 2048):
            ticks[i] = ticks[i]._replace(pending=4096)
        for i in (2049, 2050):
            ticks[i] = ticks[i]._replace(pending=1026)
        with self.assertRaisesRegex(ValueError, "high water at tick 2051"):
            admission(ticks, 1024, 4095)

    def test_fill_while_still_above_low_extends_latch(self):
        ticks = stalled(2048, early_resume=True)[3:3+2050]
        ticks[-1] = ticks[-1]._replace(pending=1027)
        with self.assertRaisesRegex(ValueError, "resume above low water at tick 2050"):
            admission(ticks, 1024, 4095)

    def test_submit_latch_can_precede_fill(self):
        ticks = tail()[3:7]
        for i, (accepted, pending) in enumerate([(1, 2), (2, 3), (2, 2), (3, 4)]):
            ticks[i] = ticks[i]._replace(accepted=accepted, pending=pending)
        # At high=3 the submit can latch. At high=4 only the fill can.
        self.assertEqual(admission(ticks, 1, 3)["episodes"], 1)
        with self.assertRaisesRegex(ValueError, "resume above low water at tick 4"):
            admission(ticks, 1, 4)

    def test_whole_generation_requires_all_facts(self):
        from verify_sidecar_sync_v1 import valid_capacity
        meta = tail()[1]._replace(mode="normal", capacity=240000, verified_facts=96000)
        self.assertTrue(valid_capacity(meta, 48000))
        self.assertFalse(valid_capacity(meta._replace(verified_facts=95998), 48000))
        self.assertFalse(valid_capacity(meta._replace(capacity=239999), 48000))
        self.assertFalse(valid_capacity(tail()[1]._replace(capacity=2560), 512))

    def test_reject_skip_after_empty_queue(self):
        rows = tail()
        rows[3] = rows[3]._replace(accepted=0, delivered=0, credits=0, free=4099,
                                   report_begin_ns=0, report_end_ns=0, ack_before=0, ack_after=0)
        with self.assertRaisesRegex(ValueError, "skip below low water at tick 1"):
            self.parse(rows)

    def test_unobserved_tail_is_included_only_in_actual_latency(self):
        result = self.parse(tail())
        self.assertEqual(result["admission"], dict(episodes=0, longest_skipped=0,
                                                  max_resume_ns=None, trailing_skipped=0))
        self.assertEqual(result["max_age_ns"], 100)
        self.assertEqual(result["pending_end"], 1)
        self.assertEqual(result["tail_ns"], 100_000_020)
        self.assertEqual(result["latency_lower_ns"]["count"], 1024)
        self.assertEqual(result["latency_lower_ns"]["max"], 100_000_030)
        self.assertEqual(result["latency_lower_ns"]["total"], 1023*30+100_000_030)
        self.assertEqual(result["latency_upper_ns"]["max"], 100_000_090)
        self.assertEqual(result["latency_upper_ns"]["over_50ms"], 1)
        self.assertEqual(result["worst_fact"], 1024)
        self.assertEqual(result["batch_ex_pause_ns"]["max"], 50)
        self.assertEqual(result["head_sync_ns"]["max"], 10)
        self.assertEqual(result["data_sync_ns"]["max"], 10)
        self.assertEqual(result["other_ns"]["max"], 30)
        self.assertEqual(result["gap_ns"]["count"], 512)

    def test_reject_incorrect_final_group(self):
        rows = tail()
        rows[1] = rows[1]._replace(syncs=512)
        rows[514] = rows[514]._replace(delivered=1022, pending=2, ack_before=1022, ack_after=1022)
        rows[-2:] = [rows[-1]._replace(first=1023)]
        with self.assertRaises(ValueError):
            self.parse(rows)

    def test_reject_stale_capacity(self):
        rows = tail()
        rows[3] = rows[3]._replace(delivered=1, pending=1, oldest_ns=100, ack_before=1, ack_after=1)
        rows[4] = rows[4]._replace(free=4093)
        # Batch 1 is already retired before the capacity observation on tick 2.
        with self.assertRaises(ValueError):
            self.parse(rows)

    def test_partial_ack_inside_a_synced_batch(self):
        rows = tail()
        rows[3] = rows[3]._replace(delivered=1, pending=1, oldest_ns=100, ack_before=1, ack_after=1)
        self.assertEqual(self.parse(rows)["max_pending"], 1)
        # The identical count is impossible before data sync or after completion.
        for phase in (0, 2):
            rows[3] = rows[3]._replace(ack_before=phase, ack_after=phase)
            with self.assertRaises(ValueError):
                self.parse(rows)


    def test_reject_untrustworthy_samples(self):
        rows = tail()
        for index, change in (
            (1, dict(verified_facts=1023)), (1, dict(syncs=511)),
            (1, dict(drained_ns=rows[1].drained_ns+1)),
            (3, dict(due_ns=1)), (3, dict(free=4095)), (3, dict(report_end_ns=111)),
            (3, dict(delivered=0, pending=2, oldest_ns=100)),
            (3, dict(ack_after=0)), (3, dict(free_after=2)),
            (4, dict(free_before=1)), (1, dict(joined_ns=1)),
            (514, dict(delivered=1024, pending=0, oldest_ns=0)),
            (-1, dict(first=1022)), (-1, dict(head_end_ns=rows[1].pause_begin_ns+1)),
            (-1, dict(data_begin_ns=rows[1].pause_end_ns-1)),
            (-1, dict(begin_ns=rows[-2].end_ns-1)),
        ):
            with self.subTest(index=index, change=change), self.assertRaises(ValueError):
                changed = rows.copy()
                changed[index] = rows[index]._replace(**change)
                self.parse(changed)
        for broken in (rows[:-1], rows+[rows[-1]]):
            with self.assertRaises(ValueError):
                self.parse(broken)


if __name__ == "__main__":
    unittest.main()
