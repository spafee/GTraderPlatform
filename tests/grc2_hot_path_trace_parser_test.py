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
    def check(self, owner, worker="", expected=WINDOWS, scheduled=False, group_owner=None,
              reports=False):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "trace.100").write_text(owner)
            (root / "trace.101").write_text(worker)
            return check_trace_files(sorted(root.glob("trace.*")), expected,
                                     scheduled=scheduled, group_owner=group_owner, reports=reports)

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

    def test_scheduled_owner_requires_a_worker_sync(self):
        label = "scheduled_causal_tick"
        owner = (2 * pair(label)).replace("write(2, ", "write(2<pipe:[123]>, ")
        sync = "fsync(4</tmp/gtrader-worker/fills.gtw>) = 0\n"
        self.assertEqual(self.check(owner, sync, scheduled=True), 2)
        with self.assertRaisesRegex(TraceViolation, "non-owner thread"):
            self.check(sync + owner, "fsync(4</tmp/other.gtw>) = 0\n", scheduled=True)
        with self.assertRaisesRegex(TraceViolation, "repeated"):
            self.check(pair(label), sync, scheduled=True)

    def test_group_owner_requires_an_in_window_worker_sync(self):
        for owner, name in (("execution", "fills.gtw"), ("strategy", "group-peer.gqd")):
            with self.subTest(owner=owner):
                label = f"host_group_{owner}"
                begin = "100.000000 " + marker("BEGIN", label) + "\n"
                end = "101.000000 " + marker("END", label) + "\n"
                sync = f"fsync(4</tmp/gtrader-worker/{name}>) = 0\n"
                inside = "100.500000 " + sync
                self.assertEqual(self.check(begin + end, inside, group_owner=owner), 1)
                for worker in ("99.990000 " + sync, "101.010000 " + sync,
                               "100.500000 fsync(4</tmp/other.gtw>) = 0\n"):
                    with self.assertRaisesRegex(TraceViolation, "non-owner thread"):
                        self.check(begin + end, worker, group_owner=owner)
                with self.assertRaisesRegex(TraceViolation, "non-owner thread"):
                    self.check(inside + begin + end, "", group_owner=owner)
                with self.assertRaisesRegex(TraceViolation, "timestamp"):
                    self.check(pair(label), inside, group_owner=owner)
                with self.assertRaisesRegex(TraceViolation, "forbidden syscall"):
                    self.check(begin + '100.250000 openat(AT_FDCWD, "/dev/null", O_RDONLY) = 3\n'
                               + end, inside, group_owner=owner)

    def test_reports_require_a_data_sync_spanning_the_owner_window(self):
        begin = "100.100000 " + marker("BEGIN", "protected_reports") + "\n"
        end = "100.200000 " + marker("END", "protected_reports") + "\n"
        owner = (begin + end).replace("write(2, ", "write(2<pipe:[42]>, ")
        data = "5</tmp/gtrader-reports-4m7cD7/reports.msf>"
        write = f'100.020000 write({data}, "MSF1", 4) = 4\n'
        sync = f"100.300000 fsync({data}) = 0\n"
        self.assertEqual(self.check(owner, write + sync, reports=True), 1)
        early_sync = sync.replace("100.300000", "100.050000")
        late_write = write.replace("100.020000", "100.250000")
        for worker in (
            write, sync,
            write + sync.replace("5<", "6<"),
            write + sync.replace("= 0", "= -1 EIO"),
            write.replace("100.020000", "100.150000") + sync,
            write + sync.replace("100.300000", "100.150000"),
            (write + sync).replace("reports.msf", "reports.msf.head"),
            write + early_sync + late_write + sync,
        ):
            with self.subTest(worker=worker), self.assertRaisesRegex(TraceViolation, "non-owner"):
                self.check(owner, worker, reports=True)
        with self.assertRaisesRegex(TraceViolation, "non-owner"):
            self.check(write + owner + sync, reports=True)

    def test_reports_reject_owner_waits_and_injected_io(self):
        begin = "100.100000 " + marker("BEGIN", "protected_reports") + "\n"
        end = "100.200000 " + marker("END", "protected_reports") + "\n"
        for call in (
            "futex(0x123, FUTEX_WAIT, 0, NULL) = 0",
            'openat(AT_FDCWD</tmp>, "/dev/null", O_RDONLY|O_CLOEXEC) = 7</dev/null>',
        ):
            with self.subTest(call=call), self.assertRaisesRegex(
                    TraceViolation, "forbidden syscall in owner window protected_reports"):
                self.check(begin + "100.140000 " + call + "\n" + end, reports=True)

    def test_scheduled_owner_wait_is_rejected(self):
        label = "scheduled_causal_tick"
        owner = "\n".join((marker("BEGIN", label), "futex(0x0, FUTEX_WAIT, 0, NULL) = 0",
                           marker("END", label)))
        with self.assertRaisesRegex(TraceViolation, "futex"):
            self.check(owner, scheduled=True)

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
