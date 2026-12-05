#!/usr/bin/env python3
"""Offline parser cases for durable Risk owner syscall evidence."""

import tempfile
import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_durable_risk_hotpath_trace import (
    EXPECTED_WINDOWS,
    TraceViolation,
    inspect,
    is_injected_open,
    measure_worker_journal_syscalls,
    require_worker_journal_io,
)


def marker(kind, label):
    message = f"GTRADER_RISK_{kind}:{label}\\n"
    length = len(message) - 1
    return f'write(2, "{message}", {length}) = {length}'


class TraceParserTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def trace(self, tid, lines):
        path = self.root / f"trace.{tid}"
        path.write_text("\n".join(lines) + "\n")
        return path

    def test_all_expected_windows_on_one_tid(self):
        expected = EXPECTED_WINDOWS["gtrader_risk_cancel_liability_test"]
        path = self.trace(101, [line for label in sorted(expected) for line in (
            marker("BEGIN", label), marker("END", label)
        )])
        self.assertIsNone(inspect([path], expected)[1])

    def test_strace_column_aligned_markers(self):
        expected = {"cancel_register"}
        path = self.trace(101, [
            marker("BEGIN", "cancel_register").replace(" =", "             ="),
            marker("END", "cancel_register").replace(" =", "               ="),
        ])
        self.assertIsNone(inspect([path], expected)[1])

    def test_forbidden_syscall_in_window(self):
        expected = {"cancel_register"}
        path = self.trace(101, [
            marker("BEGIN", "cancel_register"),
            'openat(AT_FDCWD, "/tmp/risk.wal", O_RDONLY) = 3',
            marker("END", "cancel_register"),
        ])
        _, violation = inspect([path], expected)
        self.assertIsNotNone(violation)

    def test_expected_window_set_is_exact(self):
        path = self.trace(101, [
            marker("BEGIN", "cancel_register"),
            marker("END", "cancel_register"),
        ])
        with self.assertRaisesRegex(TraceViolation, "owner windows differ"):
            inspect([path], {"cancel_register", "cancel_transfer"})

    def test_cross_tid_window_is_rejected(self):
        first = self.trace(101, [marker("BEGIN", "cancel_register")])
        second = self.trace(102, [marker("END", "cancel_register")])
        with self.assertRaises(TraceViolation):
            inspect([first, second], {"cancel_register"})

    def test_live_correction_sync_must_succeed_on_a_worker(self):
        owner = self.trace(101, ["fsync(3</tmp/example/group.gtc>) = 0"])
        worker = self.trace(102, ["fsync(3</tmp/example/group.gtc>) = -1 EIO"])
        with self.assertRaisesRegex(TraceViolation, "non-owner TID"):
            require_worker_journal_io([owner, worker], owner, "group.gtc")
        worker = self.trace(102, ["fdatasync(3</tmp/example/group.gtc>) = 0"])
        require_worker_journal_io([owner, worker], owner, "group.gtc")

    def test_live_journal_write_and_sync_must_share_the_worker_tid(self):
        owner = self.trace(101, [])
        writer = self.trace(102, ['write(3</tmp/example/group.gtc>, "frame", 5) = 5'])
        syncer = self.trace(103, ["fsync(3</tmp/example/group.gtc>) = 0"])
        with self.assertRaisesRegex(TraceViolation, "write and sync"):
            require_worker_journal_io([owner, writer, syncer], owner, "group.gtc", True)
        writer = self.trace(102, [
            'write(3</tmp/example/group.gtc>, "frame", 5) = 5',
            "fsync(3</tmp/example/group.gtc>) = 0",
        ])
        require_worker_journal_io([owner, writer, syncer], owner, "group.gtc", True)

    def test_fill_journals_require_writes_then_syncs_on_one_worker(self):
        owner = self.trace(101, [])
        risk = ['write(3</tmp/example/live-fill.grk>, "frame", 5) = 5',
                "fsync(3</tmp/example/live-fill.grk>) = 0"]
        oms = ['pwrite64(4</tmp/example/live-fill.omj>, "frame", 5, 0) = 5',
               "fdatasync(4</tmp/example/live-fill.omj>) = 0"]
        worker = self.trace(102, risk + oms)
        other = self.trace(103, oms)
        journals = ("live-fill.grk", "live-fill.omj")
        require_worker_journal_io([owner, worker, other], owner, journals, True)
        worker = self.trace(102, risk)
        with self.assertRaisesRegex(TraceViolation, "one non-owner TID"):
            require_worker_journal_io([owner, worker, other], owner, journals, True)
        worker = self.trace(102, risk + list(reversed(oms)))
        with self.assertRaisesRegex(TraceViolation, "write and sync"):
            require_worker_journal_io([owner, worker], owner, journals, True)

    def test_injected_open_matches_only_open_syscalls(self):
        self.assertTrue(is_injected_open('openat(AT_FDCWD, "/dev/null", O_RDONLY) = 3'))
        self.assertTrue(is_injected_open('open("/dev/null", O_RDONLY) = 3'))
        self.assertFalse(is_injected_open('read(3, "/dev/null", 8) = 8'))

    def test_timed_journals_measure_only_the_named_operation(self):
        owner = self.trace(101, [
            f"20.000000 {marker('BEGIN', 'live_cancel_submit')} <0.000005>",
            f"20.001000 {marker('END', 'live_cancel_submit')} <0.000002>",
        ])
        other = self.trace(102, [
            "19.999999 fsync(3</tmp/run/cancel.grk>) = 0 <0.000090>",
            "20.000070 pwrite64(3</tmp/run/cancel.grk>, \"x\", 1, 0) = 1 <0.000010>",
            "20.000100 fsync(3</tmp/run/cancel.grk>) = 0 <0.000040>",
            "20.000160 fsync(3</tmp/run/cancel.grk>) = -1 EIO <0.000010>",
            "20.000990 fsync(3</tmp/run/cancel.grk>) = 0 <0.000090>",
        ])
        self.assertEqual(measure_worker_journal_syscalls(
            [owner, other], owner, "live_cancel_submit", ("cancel.grk",)),
            {"cancel.grk": {"write_calls": 1, "write_ns": 10000,
                            "sync_calls": 1, "sync_ns": 40000}})


if __name__ == "__main__":
    unittest.main()
