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

    def test_injected_open_matches_only_open_syscalls(self):
        self.assertTrue(is_injected_open('openat(AT_FDCWD, "/dev/null", O_RDONLY) = 3'))
        self.assertTrue(is_injected_open('open("/dev/null", O_RDONLY) = 3'))
        self.assertFalse(is_injected_open('read(3, "/dev/null", 8) = 8'))


if __name__ == "__main__":
    unittest.main()
