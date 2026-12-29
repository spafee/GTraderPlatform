"""Replay archived three-host drills only in the repository test suite."""
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
EARLY = ROOT / "docs/verification/linux-399-1228"
LATE = ROOT / "docs/verification/linux-399-1229"
sys.path[:0] = [str(EARLY), str(LATE)]
import verify as matrix
import verify_limits
from vm import verify as vm


class RecordedTakeovers(unittest.TestCase):
    def recording(self, lines):
        path = Mock(spec=Path)
        path.read_text.return_value = "\n".join(lines)
        return path

    def test_historical_outcomes(self):
        with redirect_stdout(io.StringIO()):
            matrix.verify(EARLY / "armed.jsonl", 3)
            matrix.verify(LATE / "late-matrix.jsonl", 3)
            matrix.verify_dual(LATE / "late-dual.jsonl")
            for path, rounds, legacy in ((EARLY / "full.jsonl", 3, True),
                                         (EARLY / "recheck.jsonl", 1, True),
                                         (LATE / "main-first.jsonl", 3, False)):
                with self.subTest(path=path):
                    with self.assertRaises(SystemExit) as failure:
                        matrix.verify(path, rounds, legacy)
                    self.assertEqual(failure.exception.code, 1)

    def test_matrix(self):
        # Keep every placement intact and alter only one recorded event in memory.
        original = (LATE / "late-matrix.jsonl").read_text().splitlines()
        backwards = json.loads(original[0])["observed_us"]
        backwards[-1][1] = 0
        for case, change in (("partition", dict(observed_us=backwards)), ("zero_cash", dict(held=0)), ("zero_changed", dict(facts=4)),
                             ("zero_lost_grant", dict(stale_rejected=0)), ("no_proof", dict(grant_us=1)),
                             ("partition", dict(old_submit=906)), ("loss_corrupt", dict(reason="MISMATCH")),
                             ("zero_prefix", dict(recovered=0)), ("loss", dict(accepted_us=0)),
                             ("partition", dict(off_us=1)), ("partition", dict(heartbeat_link="netem")),
                             ("loss", dict(rto_ns=10_000_000_001, ack_rto_met=False, protected_us=11_000_000))):
            lines = original.copy()
            i = next(i for i, line in enumerate(lines) if json.loads(line)["case"] == case)
            lines[i] = json.dumps(dict(json.loads(lines[i]), **change))
            with self.subTest(case=case, change=change), self.assertRaises(ValueError):
                matrix.verify(self.recording(lines), 3)

    def test_observation_within_detection(self):
        lines = (LATE / "late-matrix.jsonl").read_text().splitlines()
        row = json.loads(lines[0])
        events = row["observed_us"]
        # Both event timestamps and the detection duration truncate to us.
        events[-1][1] = events[-2][1] + row["detect_us"] + 1
        lines[0] = json.dumps(row)
        with redirect_stdout(io.StringIO()):
            matrix.verify(self.recording(lines), 3)
        events[-1][1] += 1
        lines[0] = json.dumps(row)
        with self.assertRaises(ValueError):
            matrix.verify(self.recording(lines), 3)

    def test_duplicate_archive_fields(self):
        for name, check, field in (("late-dual.jsonl", matrix.verify_dual, "blocked_ns"),
                                   ("late-matrix.jsonl", lambda p: matrix.verify(p, 3), "grant_us"),
                                   ("netem.jsonl", verify_limits.load, "verified")):
            lines = (LATE / name).read_text().splitlines()
            lines[0] = '{"' + field + '": 0, ' + lines[0][1:]
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "duplicate"):
                with patch.object(Path, "read_text", return_value="\n".join(lines)):
                    check(LATE / name)

    def test_dual_exit(self):
        lines = (LATE / "late-dual.jsonl").read_text().splitlines()
        first = json.loads(lines[0])
        for change in (dict(grant_us=1), dict(verified=8), dict(both_off_ns=True), dict(prefix=False)):
            lines[0] = json.dumps(dict(first, **change))
            with self.subTest(change=change), self.assertRaises(ValueError):
                matrix.verify_dual(self.recording(lines))

    def test_vm_matrices(self):
        for kind in ("single", "controller", "replicated"):
            path = EARLY / "vm" / (kind + ".jsonl")
            with redirect_stdout(io.StringIO()):
                vm.check(path, kind)
            lines = path.read_text().splitlines()
            duplicate = '{"verified": 0, ' + lines[0][1:]
            for bad in (lines[:-1], [lines[0], *lines], [duplicate, *lines[1:]]):
                with self.subTest(kind=kind), self.assertRaises(ValueError):
                    vm.check(self.recording(bad), kind)

    def test_single_vm(self):
        lines = (EARLY / "vm/single.jsonl").read_text().splitlines()
        first = json.loads(lines[0])
        for change in (dict(old=False), dict(off_us=0), dict(recovered=0), dict(late_hold=0),
                       dict(stale_rejected=2), dict(local_at_start=False), dict(accepted_us=0),
                       dict(grant_us=0), dict(ack_rto_met=False), dict(observed_us=[])):
            lines[0] = json.dumps(dict(first, **change))
            with self.subTest(change=change), self.assertRaises(ValueError):
                vm.check(self.recording(lines), "single")
        # The VM archive gates first acceptance and reports a separate ACK diagnostic.
        lines[0] = json.dumps(dict(first, rto_ns=10_000_000_001, ack_rto_met=False,
                                   protected_us=11_000_000))
        with redirect_stdout(io.StringIO()):
            vm.check(self.recording(lines), "single")

    def test_two_vms(self):
        for kind in ("controller", "replicated"):
            lines = (EARLY / "vm" / (kind + ".jsonl")).read_text().splitlines()
            first = json.loads(lines[0])
            for change in (dict(issuer=False), dict(terms=[True, 2, 3]), dict(both_off_ns=True),
                           dict(verified=8.0), dict(final_hold=False), dict(missing_record_blocked=1),
                           dict(fenced_ns=first["fault_to_accept_ns"] + 1),
                           dict(survivor_readback=False), dict(changed_fill_blocked=False)):
                lines[0] = json.dumps(dict(first, **change))
                with self.subTest(kind=kind, change=change), self.assertRaises(ValueError):
                    vm.check(self.recording(lines), kind)
        for src, kind in (("replicated", "controller"), ("controller", "replicated")):
            with self.subTest(src=src, kind=kind), self.assertRaises(ValueError):
                vm.check(EARLY / "vm" / (src + ".jsonl"), kind)

    def test_netem(self):
        rows = verify_limits.load("netem.jsonl")
        first = rows[0]
        # This is a diagnostic run. A reported miss must agree with its duration.
        verify_limits.verify_netem([dict(first, rto_ns=10_000_000_001, ack_rto_met=False,
                                          protected_us=11_000_000), *rows[1:]])
        for change in (dict(old_cancel_request=92), dict(fresh=None), dict(trial=False),
                       dict(fault="partition"), dict(heartbeat_link="loopback_relay"),
                       dict(ack_rto_met=False), dict(protected_us=1)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                verify_limits.verify_netem([dict(first, **change), *rows[1:]])


if __name__ == "__main__":
    unittest.main()
