"""A migrated owner window must reject storage calls on its own thread."""

import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_spsc_hot_path_trace import TraceViolation, check_trace_files


def marker(kind, label="bridge_take_apply", returned=None):
    message = f"GTRADER_SPSC_{kind}:{label}\n"
    count = len(message)
    return (f'write(2, "GTRADER_SPSC_{kind}:{label}\\n", {count}) = '
            f'{count if returned is None else returned}')


class ParserTest(unittest.TestCase):
    def check(self, owner, worker="", label="bridge_take_apply"):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "trace.100").write_text(owner)
            (root / "trace.101").write_text(worker)
            return check_trace_files(sorted(root.glob("trace.*")), label)

    def test_background_storage_does_not_contaminate_owner(self):
        self.assertEqual(self.check(marker("BEGIN") + "\n" + marker("END") + "\n",
                                    'fsync(3) = 0\n'), 1)

    def test_positive_control_open_is_rejected(self):
        with self.assertRaisesRegex(TraceViolation, "openat"):
            self.check(marker("BEGIN") + '\nopenat(AT_FDCWD, "/dev/null", O_RDONLY) = 3\n'
                       + marker("END") + "\n")

    def test_missing_unbalanced_malformed_or_split_markers_fail(self):
        for owner, worker in (
            ("", ""),
            (marker("BEGIN") + "\n", ""),
            (marker("END") + "\n", ""),
            (marker("BEGIN", returned=1) + "\n" + marker("END") + "\n", ""),
            (marker("BEGIN") + "\n", marker("END") + "\n"),
        ):
            with self.subTest(owner=owner, worker=worker):
                with self.assertRaises(TraceViolation):
                    self.check(owner, worker)

    def test_gateway_claim_window_and_negative_cases(self):
        label = "gateway_claim"
        begin = marker("BEGIN", label)
        end = marker("END", label)
        self.assertEqual(self.check(begin + "\n" + end + "\n",
                                    'fsync(5) = 0\n', label), 1)
        for owner, worker in (
            ("", ""),
            (begin + "\n", ""),
            (begin + "\n", end + "\n"),
            (begin + '\nopenat(AT_FDCWD, "/dev/null", O_RDONLY) = 3\n'
             + end + "\n", ""),
            (begin + "\n" + marker("END", label, returned=1) + "\n", ""),
        ):
            with self.subTest(owner=owner, worker=worker):
                with self.assertRaises(TraceViolation):
                    self.check(owner, worker, label)

    def test_authority_revocation_owner_window(self):
        label = "bridge_revocation_apply"
        begin = marker("BEGIN", label)
        end = marker("END", label)
        self.assertEqual(self.check(begin + "\n" + end + "\n",
                                    'fsync(5) = 0\n', label), 1)
        with self.assertRaisesRegex(TraceViolation, "openat"):
            self.check(begin + '\nopenat(AT_FDCWD, "/dev/null", O_RDONLY) = 3\n'
                       + end + "\n", label=label)

    def test_cancel_credential_owner_window(self):
        label = "cancel_owner_apply"
        begin = marker("BEGIN", label)
        end = marker("END", label)
        self.assertEqual(self.check(begin + "\n" + end + "\n",
                                    'fsync(5) = 0\n', label), 1)
        with self.assertRaisesRegex(TraceViolation, "openat"):
            self.check(begin + '\nopenat(AT_FDCWD, "/dev/null", O_RDONLY) = 3\n'
                       + end + "\n", label=label)


if __name__ == "__main__":
    unittest.main()
