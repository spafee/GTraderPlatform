"""Verify heartbeat ordering and partition evidence without running a guest."""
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

    def verify(self, case, **changes):
        confirmed = int(case == "partition")
        row = dict(direction=0, trial=0, enforce_performance=True, case=case, result="ACK",
                   fault="partition", heartbeat_link="loopback_relay", dropped_ping=4,
                   drop_observed_ns=100_000, reconnected_pong=5, detect_us=300_000,
                   old_submit=904, old_cancel_order=903, old_cancel_request=91, stale_rejected=2,
                   fresh="100000000325", confirmed_prefix=confirmed, local_at_start=confirmed,
                   recovered=4 - confirmed, reconstructed_from_receiver=4 - confirmed,
                   new_facts=4, verified=8, late_hold=4, final_hold=0,
                   phase_ns=dict(detection=300_000_000, revoke=1, query=1,
                                 rebuild_and_reconcile=1, grant=1, first_accept=1),
                   fault_to_accept_ns=300_000_005, rto_ns=300_000_006,
                   accept_rto_met=True, ack_rto_met=True)
        row.update(changes)
        with patch.object(evidence, "EXPECTED", {case: "ACK"}), redirect_stdout(io.StringIO()):
            evidence.verify(["1/1 Test: counter_host_loss_v1", json.dumps(row)], True)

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


if __name__ == "__main__":
    unittest.main()
