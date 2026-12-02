#!/usr/bin/env python3
"""Offline parser cases for owner/durable per-thread syscall evidence."""

import tempfile
import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_owner_durable_boundary_trace import TraceViolation, check_trace_files


def marker(kind, label):
    message = f"GTRADER_HOT_{kind}:{label}\\n"
    return f'write(2, "{message}", {len(message) - 1}) = {len(message) - 1}'


class TraceParserTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def trace(self, tid, lines):
        path = self.root / f"trace.{tid}"
        path.write_text("\n".join(lines) + "\n")
        return path

    def clean(self):
        business = self.trace(101, [
            marker("BEGIN", "business_route"),
            marker("END", "business_route"),
            marker("BEGIN", "business_projection"),
            marker("END", "business_projection"),
        ])
        ingress = self.trace(102, [
            marker("BEGIN", "ingress_owner"),
            marker("END", "ingress_owner"),
        ])
        workers = [self.trace(103 + i, [
            marker("WORKER", name), "fsync(3) = 0"
        ]) for i, name in enumerate(("grc1_sync", "gro2_sync", "ingress_sync"))]
        return [business, ingress, *workers]

    def test_clean(self):
        self.assertEqual(check_trace_files(self.clean()), 3)

    def test_strace_aligned_successful_sync(self):
        paths = self.clean()
        paths[-1].write_text(paths[-1].read_text().replace(
            "fsync(3) = 0", "fsync(3)                                = 0"))
        self.assertEqual(check_trace_files(paths), 3)

    def test_missing_trace(self):
        with self.assertRaises(TraceViolation):
            check_trace_files([])

    def test_owner_open(self):
        paths = self.clean()
        lines = paths[0].read_text().splitlines()
        lines.insert(1, 'openat(AT_FDCWD, "/dev/null", O_RDONLY) = 3')
        paths[0].write_text("\n".join(lines) + "\n")
        with self.assertRaisesRegex(TraceViolation, "forbidden syscall"):
            check_trace_files(paths)

    def test_same_owner_thread(self):
        paths = self.clean()
        lines = paths[1].read_text()
        paths[0].write_text(paths[0].read_text() + lines)
        with self.assertRaises(TraceViolation):
            check_trace_files([paths[0], *paths[2:]])

    def test_unfinished_marker(self):
        paths = self.clean()
        paths[1].write_text(marker("BEGIN", "ingress_owner") + "\n")
        with self.assertRaises(TraceViolation):
            check_trace_files(paths)

    def test_malformed_marker(self):
        paths = self.clean()
        paths[0].write_text(paths[0].read_text().replace(
            'write(2, "GTRADER_HOT_BEGIN:business_route\\n",',
            'write(2, "GTRADER_HOT_BEGIN:business_route",', 1))
        with self.assertRaisesRegex(TraceViolation, "malformed marker"):
            check_trace_files(paths)

    def test_extra_marker(self):
        paths = self.clean()
        paths[0].write_text(paths[0].read_text() +
                            marker("BEGIN", "business_route") + "\n")
        with self.assertRaises(TraceViolation):
            check_trace_files(paths)

    def test_missing_worker_sync(self):
        paths = self.clean()
        paths[-1].write_text(marker("WORKER", "ingress_sync") + "\n")
        with self.assertRaises(TraceViolation):
            check_trace_files(paths)

    def test_failed_worker_sync(self):
        paths = self.clean()
        paths[-1].write_text(paths[-1].read_text().replace(
            "fsync(3) = 0", "fsync(3) = -1 EIO (Input/output error)"))
        with self.assertRaises(TraceViolation):
            check_trace_files(paths)

    def test_intervening_worker_syscall(self):
        paths = self.clean()
        paths[-1].write_text(paths[-1].read_text().replace(
            "fsync(3) = 0", "fstat(3, ...) = 0\nfsync(3) = 0"))
        with self.assertRaises(TraceViolation):
            check_trace_files(paths)


if __name__ == "__main__":
    unittest.main()
