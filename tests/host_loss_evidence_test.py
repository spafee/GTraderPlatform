"""Verify heartbeat ordering and recovery evidence without running a guest."""
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock, patch

import counter_host_loss_v1_test as host

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import check_host_loss_evidence as evidence


class HeartbeatLoss(unittest.TestCase):
    def observe(self, ready, elapsed, sent=1000):
        old, standby = Mock(), Mock()
        old.stdout.readline.return_value = "DROPPED 4 netem\n"
        streams = [actor.stdout for actor in (old, standby)]
        with patch.object(host.select, "select", return_value=([streams[i] for i in ready], [], [])), \
                patch.object(host.time, "monotonic_ns", side_effect=[sent, elapsed]):
            return host.observe_probe_loss(old, standby, "netem", 0)

    def test_injection_after_timeout_is_rejected(self):
        with self.assertRaisesRegex(RuntimeError, "fourth probe sent too late"):
            self.observe([0], 307_000_000, sent=306_000_000)

    def test_loss_must_be_observed_before_suspicion(self):
        self.assertEqual(self.observe([0], 80_000_000), 80_000_000)
        # If both pipes are readable the order is unknown. A delayed or
        # fragmented diagnostic must also finish before the original timeout.
        for ready, elapsed in (([1], 0), ([0, 1], 0), ([], 0), ([0], 300_000_000)):
            with self.subTest(ready=ready, elapsed=elapsed), self.assertRaises(RuntimeError):
                self.observe(ready, elapsed)

    def check_row(self, row, **changes):
        expected = {row["case"]: row["result"]}
        with patch.object(evidence, "EXPECTED", expected), redirect_stdout(io.StringIO()):
            evidence.verify(["1/1 Test: counter_host_loss_v1", json.dumps(dict(row, **changes))], True)

    def test_one_ctest_section(self):
        header = "82/233 Test: counter_host_loss_v1"
        end = "<end of output>"
        expected = {"no_proof": "NO_PROOF", "zero_no_proof": "NO_PROOF"}
        common = dict(direction=0, trial=0, enforce_performance=True, result="NO_PROOF",
                      detect_us=300_000, fault="partition", fresh=None)
        first = json.dumps(dict(common, case="no_proof", confirmed_prefix=1))
        second = json.dumps(dict(common, case="zero_no_proof", confirmed_prefix=0))
        with patch.object(evidence, "EXPECTED", expected), redirect_stdout(io.StringIO()):
            for log in ([header, first, end, header, second, end],
                        [header, first, second, end, "  " + header, end],
                        [header, first, second, "  " + first, end]):
                with self.subTest(log=log), self.assertRaises(ValueError):
                    evidence.verify(log, True)
            # Ignore other tests' JSON. Whitespace around the actual header
            # and records must not hide a sample or turn it into a duplicate.
            evidence.verify(["81/233 Test: other", first, end,
                             "82/233 Testing: counter_host_loss_v1", "  " + header + "\r\n",
                             "Output:", "----", "  " + first, "\t" + second, end,
                             "83/233 Test: other", second, end], True)

    def test_ambiguous_evidence(self):
        for raw in ('{"verified": 2, "verified": 8}',
                    '{"phase_ns": {"grant": 0, "grant": 10}}'):
            with self.subTest(raw=raw), self.assertRaisesRegex(ValueError, "duplicate"):
                evidence.verify(["1/1 Test: counter_host_loss_v1", raw], True)

    def verify(self, case, **changes):
        confirmed = int(not case.startswith("zero_"))
        row = dict(direction=0, trial=0, enforce_performance=True, case=case, result="ACK",
                   detect_us=300_000,
                   fresh="100000000325", confirmed_prefix=confirmed, local_at_start=confirmed,
                   recovered=4 - confirmed, reconstructed_from_receiver=4 - confirmed,
                   new_facts=4, verified=8, late_hold=4, final_hold=0,
                   phase_ns=dict(detection=300_000_000, revoke=1, query=1,
                                 rebuild_and_reconcile=1, grant=1, first_accept=1),
                   fault_to_accept_ns=300_000_005, rto_ns=300_000_006,
                   grant_us=300_000, accepted_us=300_000, durable_us=300_000, protected_us=300_000,
                   accept_rto_met=True, ack_rto_met=True)
        if case in ("partition", "zero_partition"):
            row.update(fault="partition", heartbeat_link="loopback_relay", dropped_ping=4,
                       drop_observed_ns=100_000, reconnected_pong=5, stale_rejected=2,
                       old_submit=904, old_cancel_order=903, old_cancel_request=91)
        else:
            row.update(fault="kill", off_us=1234, stale_rejected=0,
                       local_at_start=int(case == "loss"))
        self.check_row(row, **changes)

    def test_partition_evidence(self):
        for case in ("partition", "zero_partition"):
            self.verify(case)
            for key, value in (("drop_observed_ns", None), ("drop_observed_ns", 300_000_000),
                               ("detect_us", 1), ("fault", "kill"), ("fresh", None),
                               ("old_cancel_request", 92), ("reconnected_pong", 4),
                               ("final_hold", 4), ("local_at_start", int(case == "zero_partition")),
                               ("reconstructed_from_receiver", 2)):
                with self.subTest(case=case, key=key, value=value), self.assertRaises(ValueError):
                    self.verify(case, **{key: value})

    def test_process_exit_evidence(self):
        for case in ("loss", "fresh_disk", "zero_prefix"):
            self.verify(case)
            for key, value in (("off_us", None), ("off_us", 300_001), ("detect_us", 1),
                               ("fault", "partition"), ("verified", 7), ("recovered", 2),
                               ("local_at_start", int(case != "loss")), ("final_hold", False),
                               ("stale_rejected", 2), ("fresh", None)):
                with self.subTest(case=case, key=key, value=value), self.assertRaises(ValueError):
                    self.verify(case, **{key: value})

    def test_receipt_timeline(self):
        self.verify("loss", protected_us=11_000_000)  # Protection follows the timed acknowledgement.
        for change in (dict(grant_us=0), dict(accepted_us=300_001), dict(durable_us=300_001),
                       dict(protected_us=299_999), dict(durable_us=None), dict(protected_us=300_000.0)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.verify("loss", **change)

    def test_unresolved_preserves_exposure(self):
        base = dict(direction=0, trial=0, enforce_performance=True, confirmed_prefix=0,
                    detect_us=300_000, fresh=None)
        lost = dict(base, case="zero_loss_no_proof", fault="kill", off_us=100, result="NO_PROOF")
        self.check_row(lost)
        for change in (dict(off_us=-1), dict(held=0), dict(stale_rejected=2)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.check_row(lost, **change)
        old = dict(base, fault="partition", old_submit=904, old_cancel_order=903,
                   old_cancel_request=91, stale_rejected=2)
        for row in (dict(old, case="zero_cash", result="BLOCKED", held=4, facts=4, reason="MISMATCH"),
                    dict(old, case="zero_changed", result="REQUERY", held=3, facts=5, position=5),
                    dict(old, case="zero_lost_grant", result="UNKNOWN", held=4, facts=4, position=4)):
            self.check_row(row)
            for change in (dict(held=0), dict(facts=0), dict(stale_rejected=0), dict(fresh="1"),
                           dict(grant_us=1), dict(old_cancel_request=92),
                           dict(new_facts=4, verified=8, final_hold=0)):
                with self.subTest(case=row["case"], change=change), self.assertRaises(ValueError):
                    self.check_row(row, **change)


if __name__ == "__main__":
    unittest.main()
