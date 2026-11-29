import sys
import tempfile
import unittest
from pathlib import Path


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_grc2_hot_path_trace import TraceViolation, check_trace_files


BEGIN = 'write(2, "GTRADER_HOT_BEGIN\\n", 18) = 18'
END = 'write(2, "GTRADER_HOT_END\\n", 16) = 16'


class TraceParserTest(unittest.TestCase):
    def check(self, owner, worker="", minimum=1):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "trace.100").write_text(owner)
            (root / "trace.101").write_text(worker)
            return check_trace_files(sorted(root.glob("trace.*")), minimum)

    def test_worker_storage_is_separate(self):
        self.assertEqual(
            self.check(f"{BEGIN}\n{END}\n", 'fsync(3) = 0\n'), 1
        )

    def test_owner_open_is_rejected(self):
        with self.assertRaisesRegex(TraceViolation, "openat"):
            self.check(
                f'{BEGIN}\nopenat(AT_FDCWD, "/dev/null", O_RDONLY) = 3\n{END}\n'
            )

    def test_missing_or_unbalanced_windows_fail(self):
        for trace in ("", f"{BEGIN}\n", f"{END}\n", f"{BEGIN}\n{BEGIN}\n"):
            with self.subTest(trace=trace):
                with self.assertRaises(TraceViolation):
                    self.check(trace)

    def test_required_window_count(self):
        with self.assertRaisesRegex(TraceViolation, "expected at least"):
            self.check(f"{BEGIN}\n{END}\n", minimum=5)


if __name__ == "__main__":
    unittest.main()
