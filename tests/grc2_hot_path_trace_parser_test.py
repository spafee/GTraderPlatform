import sys
import tempfile
import unittest
from pathlib import Path


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_grc2_hot_path_trace import TraceViolation, check_trace_files


WINDOWS = (
    "classified_projection", "grc2_submit", "grc2_completion",
    "route_ready", "route_claim", "route_backpressure",
)


def marker(kind, label, returned=None):
    content = f"GTRADER_HOT_{kind}:{label}\n"
    size = len(content)
    return f'write(2, "GTRADER_HOT_{kind}:{label}\\n", {size}) = {size if returned is None else returned}'


def pair(label):
    return f"{marker('BEGIN', label)}\n{marker('END', label)}\n"


class TraceParserTest(unittest.TestCase):
    def check(self, owner, worker="", expected=WINDOWS):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "trace.100").write_text(owner)
            (root / "trace.101").write_text(worker)
            return check_trace_files(sorted(root.glob("trace.*")), expected)

    def test_worker_storage_is_separate(self):
        self.assertEqual(
            self.check("".join(map(pair, WINDOWS)), 'fsync(3) = 0\n'), 6
        )

    def test_owner_open_is_rejected(self):
        with self.assertRaisesRegex(TraceViolation, "openat"):
            self.check(
                marker("BEGIN", WINDOWS[0]) + '\nopenat(AT_FDCWD, "/dev/null", O_RDONLY) = 3\n' +
                marker("END", WINDOWS[0]) + '\n', expected=WINDOWS[:1]
            )

    def test_missing_or_unbalanced_windows_fail(self):
        for trace in ("", marker("BEGIN", WINDOWS[0]) + "\n",
                      marker("END", WINDOWS[0]) + "\n",
                      marker("BEGIN", WINDOWS[0]) + "\n" +
                      marker("BEGIN", WINDOWS[0]) + "\n"):
            with self.subTest(trace=trace):
                with self.assertRaises(TraceViolation):
                    self.check(trace)

    def test_missing_sixth_window_fails(self):
        with self.assertRaises(TraceViolation):
            self.check("".join(map(pair, WINDOWS[:5])))

    def test_split_owner_threads_fail(self):
        with self.assertRaises(TraceViolation):
            self.check("".join(map(pair, WINDOWS[:3])),
                       "".join(map(pair, WINDOWS[3:])))

    def test_partial_or_missing_marker_return_fails(self):
        for broken in (marker("BEGIN", WINDOWS[0], returned=1),
                       marker("BEGIN", WINDOWS[0]).split(" = ")[0]):
            with self.subTest(broken=broken):
                with self.assertRaises(TraceViolation):
                    self.check(broken + "\n" + marker("END", WINDOWS[0]) + "\n",
                               expected=WINDOWS[:1])


if __name__ == "__main__":
    unittest.main()
