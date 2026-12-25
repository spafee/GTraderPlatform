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


def window(label, start, end):
    return (f"{start}.100000 {marker('BEGIN', label)}\n"
            f"{end}.200000 {marker('END', label)}\n").replace("write(2, ", "write(2<pipe:[42]>, ")


REPORTS = window("protected_reports", 100, 100)
FIRST_RECEIVE = window("gateway_first_receive", 101, 101)
GATEWAY = window("memory_gateway", 102, 102)
CANCEL_RECEIVE = window("gateway_cancel_receive", 103, 103)
OWNER = REPORTS + GATEWAY
COUNTER = FIRST_RECEIVE + CANCEL_RECEIVE
FRAME = "MSF1" + "x" * 198
REPORT_WRITE = f'100.020000 write(5</tmp/test/reports.msf>, "{FRAME}", 202) = 202\n'
REPORT_SYNC = "100.300000 fsync(5</tmp/test/reports.msf>) = 0\n"
GATEWAY_WRITE = f'101.020000 write(6</tmp/test/gateway.msf>, "{FRAME}", 202) = 202\n'
GATEWAY_SYNC = "103.300000 fsync(6</tmp/test/gateway.msf>) = 0\n"


class TraceParserTest(unittest.TestCase):
    def check(self, owner, worker="", expected=WINDOWS, scheduled=False, group_owner=None,
              reports=False, extra=(), business=False):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for tid, trace in enumerate((owner, worker, *extra), 100):
                (root / f"trace.{tid}").write_text(trace)
            return check_trace_files(sorted(root.glob("trace.*")), expected,
                                     scheduled=scheduled, group_owner=group_owner, reports=reports,
                                     business=business)

    def test_business_requires_two_distinct_writers_across_both_windows(self):
        orders = window("business_orders", 110, 111)
        reports = window("business_reports", 112, 113)
        business = orders + reports
        primary = ('109.100000 write(7</tmp/run/primary.goa>, "GOA1\\1\\0"..., 1940) = 1940\n'
                   '114.100000 fsync(7</tmp/run/primary.goa>) = 0\n')
        replica = primary.replace("primary", "replica")
        self.assertEqual(self.check(business, primary, extra=(replica,), business=True), 2)
        for a, b, c in (
                (business, primary, ""), (business, primary + replica, ""),
                (business, primary, replica.replace("114.", "112.")),
                (business, primary, replica.replace("109.", "111.")),
                (business, primary, replica.replace("= 1940", "= 969")),
                (business, primary, replica.replace("1940", "1941")),
                (business, primary, replica.replace("= 0", "= -1 EIO")),
                (business, primary, replica.replace("fsync(7", "fsync(8")),
                (business, primary, replica.replace("GOA1", "OTHER")),
                (business, primary, replica.replace("114.", "110.600000 close(7</tmp/run/replica.goa>) = 0\n114.")),
                (business.replace("111.200000", "110.500000 futex(1, 2) = 0\n111.200000"), primary, replica),
                (business.replace("113.200000", "112.500000 openat(2) = 5\n113.200000"), primary, replica),
                (reports + orders, primary, replica)):
            with self.subTest(a=a, b=b, c=c), self.assertRaises(TraceViolation):
                self.check(a, b, extra=(c,), business=True)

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

    def test_two_owner_windows_and_their_independent_gateway_thread(self):
        storage = REPORT_WRITE + REPORT_SYNC
        gateway_storage = GATEWAY_WRITE + GATEWAY_SYNC
        self.assertEqual(self.check(OWNER, storage, reports=True,
                                    extra=(COUNTER, gateway_storage)), 2)
        # Per-thread files need not be ordered by role or share a worker.
        self.assertEqual(self.check(COUNTER, OWNER, reports=True,
                                    extra=(storage + gateway_storage,)), 2)

    def test_gateway_pairs_are_required_in_order_on_one_distinct_thread(self):
        storage = REPORT_WRITE + REPORT_SYNC + GATEWAY_WRITE + GATEWAY_SYNC
        for traces in (
            (REPORTS,), (OWNER,), (GATEWAY, COUNTER), (OWNER, FIRST_RECEIVE),
            (OWNER, FIRST_RECEIVE, CANCEL_RECEIVE), (OWNER + COUNTER,),
            (REPORTS, GATEWAY, COUNTER), (GATEWAY + REPORTS, COUNTER),
            (OWNER, CANCEL_RECEIVE + FIRST_RECEIVE),
            (OWNER, COUNTER + CANCEL_RECEIVE),
            (OWNER, COUNTER.replace("101.", "102.")),
            (OWNER, COUNTER.replace("103.200000 ", "")),
            (OWNER.replace("102.100000", "102.300000"), COUNTER),
        ):
            with self.subTest(traces=traces), self.assertRaises(TraceViolation):
                self.check(traces[0], storage, reports=True, extra=traces[1:])

    def test_each_data_file_needs_its_own_matching_write_and_sync(self):
        for write, sync, other, name in (
            (REPORT_WRITE, REPORT_SYNC, GATEWAY_WRITE + GATEWAY_SYNC, "reports.msf"),
            (GATEWAY_WRITE, GATEWAY_SYNC, REPORT_WRITE + REPORT_SYNC, "gateway.msf"),
        ):
            fd = write.split("write(")[1].split(",")[0]
            early_sync = sync.replace(sync[:10], write[:4] + "050000")
            late_write = write.replace(write[:10], sync[:4] + "250000")
            for worker in (
                write, sync, write + sync.replace(fd, "8" + fd[1:]),
                write + sync.replace("/tmp/test/", "/tmp/other/"),
                write + sync.replace("= 0", "= -1 EIO"),
                write + sync.replace("fsync", "fdatasync"),
                write.replace("MSF1", "MSD1") + sync,
                write.replace("= 202", "= 2") + sync,
                write.replace(FRAME, "MSF1").replace("202", "4") + sync,
                write + f"{write[:4]}060000 close({fd}) = 0\n" + sync,
                write.replace(".020000", ".150000") + sync,
                write + sync.replace(".300000", ".150000"),
                (write + sync).replace(name, name + ".head"),
                write + early_sync + late_write + sync,
            ):
                with self.subTest(worker=worker), self.assertRaisesRegex(TraceViolation, name):
                    self.check(OWNER, worker, reports=True, extra=(COUNTER, other))
            for traces in ((OWNER, COUNTER, write, sync),
                           (write + OWNER + sync, COUNTER),
                           (OWNER, write + COUNTER + sync)):
                with self.subTest(traces=traces), self.assertRaisesRegex(TraceViolation, name):
                    self.check(traces[0], other, reports=True, extra=traces[1:])

    def test_no_traced_calls_in_any_owner_or_gateway_window(self):
        storage = REPORT_WRITE + REPORT_SYNC + GATEWAY_WRITE + GATEWAY_SYNC
        for label, tid, stamp in (
            ("protected_reports", "owner", 100), ("memory_gateway", "owner", 102),
            ("gateway_first_receive", "gateway", 101), ("gateway_cancel_receive", "gateway", 103),
        ):
            for call in ("futex(0x123, FUTEX_WAIT, 0, NULL) = 0",
                         'openat(AT_FDCWD</tmp>, "/dev/null", O_RDONLY|O_CLOEXEC) = 7</dev/null>'):
                before = f"{stamp}.200000"
                injection = f"{stamp}.140000 {call}\n{before}"
                with self.subTest(label=label, call=call), self.assertRaisesRegex(
                        TraceViolation, f"forbidden syscall in {tid} window {label}"):
                    self.check(OWNER.replace(before, injection), storage, reports=True,
                               extra=(COUNTER.replace(before, injection),))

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
