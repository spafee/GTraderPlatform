"""Exercise the supervisor without spawning a trading process or sleeping."""
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import run_daily_soak as soak


class GuardTest(unittest.TestCase):
    def supervise(self, free, available, seconds, rc=0, count=200000, reopened=1,
                  position=199999, working=1, business=None, finish=None, published=None, mixed=None):
        initial = dict(MemTotal=65536, MemAvailable=32000, MemFree=8192)
        current = dict(MemAvailable=available, MemFree=free)
        child = Mock(pid=123, returncode=rc)
        child.poll.side_effect = [None, rc, rc]
        child.wait.return_value = rc

        def launch(*args, stdout, **kwargs):
            fd, = kwargs["pass_fds"]
            self.assertEqual(kwargs["executable"], f"/proc/self/fd/{fd}")
            replacement = binary.with_suffix(".new")
            replacement.write_bytes(b"replacement")
            replacement.replace(binary)
            self.assertEqual(os.pread(fd, 32, 0), b"original")
            if business is not None:
                self.assertEqual(args[0], [binary, "--soak-24h"])
                stdout.write(business.encode())
            elif mixed is not None:
                self.assertEqual(args[0], [binary, "--daily-mixed32-soak", Path("unused")])
                stdout.write(mixed.encode())
            else:
                stdout.write(f"completed=200000 pending=400000\ncount={count} reopened={reopened} position={position} working={working}\n".encode())
            stdout.flush()
            return child

        with tempfile.TemporaryDirectory() as root, patch.object(soak, "resource"), \
                patch.object(soak, "cgroup_headroom", return_value=9001), \
                patch.object(soak.os, "nice"), patch.object(soak.subprocess, "Popen", launch), \
                patch.object(soak, "memory", side_effect=[initial, current]), \
                patch.object(soak, "time") as clock:
            finished = seconds if finish is None else finish
            clock.monotonic.side_effect = [0, seconds, seconds, finished] + [
                finished if published is None else published] * 5
            clock.strftime.return_value = "test"
            soak.resource.getrusage.return_value.ru_maxrss = 1234
            summary = Path(root) / "summary.json"
            binary = Path(root) / "binary"
            binary.write_bytes(b"original")
            status = soak.run(binary, None if business is not None else Path("unused"), summary,
                              mixed32=mixed is not None)
            report = json.loads(summary.read_text())
            self.assertEqual(status == 0, report["state"] == "passed")
            return report

    @unittest.skipUnless(sys.platform == "linux", "the supervisor uses Linux procfs")
    def test_real_launch_after_path_replacement(self):
        # Exercise exec itself, without starting a workload or changing limits.
        with tempfile.TemporaryDirectory() as work, tempfile.TemporaryFile() as metrics:
            binary = Path(work) / "program"
            original = Path("/bin/echo")
            binary.symlink_to(original)
            popen = soak.subprocess.Popen

            def replace_then_launch(*args, **kwargs):
                binary.unlink()
                binary.symlink_to("/bin/false")
                return popen(*args, **kwargs)

            report = {}
            with patch.object(soak.subprocess, "Popen", replace_then_launch):
                child, _ = soak.launch([binary, "original"], work, metrics, report)
            with child:
                self.assertEqual(child.wait(timeout=10), 0)
            metrics.seek(0)
            self.assertEqual(metrics.read(), b"original\n")
            self.assertEqual(report["binary_sha256"], hashlib.sha256(original.read_bytes()).hexdigest())

    def test_launched_binary(self):
        for workload in (None, ""):
            r = self.supervise(3072, 8192, 86400, business=workload)
            self.assertEqual(r["binary_sha256"], hashlib.sha256(b"original").hexdigest())

    def test_exit_between_polls(self):
        for workload in (None, ""):
            r = self.supervise(3072, 8192, 87119, business=workload, finish=87120.5)
            self.assertEqual(r["state"], "guard_stop")
            self.assertEqual(r["guard_reasons"], ["timeout"])
        self.assertEqual(self.supervise(3072, 8192, 87119, finish=87120)["state"], "passed")

    def test_business_diagnostics(self):
        # Archived runs predate the optional crossing and per-route records.
        old = (Path(__file__).resolve().parents[1] / "docs/verification/linux-soak-1230/host-5.txt").read_text()
        self.assertEqual(soak.business_metrics(old)["totals"]["orders"], 200000)
        crossing = ("business_core_over_10us_by_ms_crossing "
                    "neither=10/199997 quote=2/2 submit=1/1 both=0/0\n")
        # Distribute the historical 13 slow samples over the 32 route records.
        def split(i):
            counts = [int(i < 8 or i == 12), int(9 <= i < 12), 0, int(i == 8)]
            slow = sum(counts)
            phases = [0] * 20
            if slow:
                phases[[0, 1, 1, 4, 14][i] if i < 5 else 19] = 1
            return (f"controller_split={i} due_A_p99_ns=1 AB_p99_ns=2 quote_p99_ns=3 submit_p99_ns=4 "
                    f"slow_bc={slow} late_input=0 queued=0 combined={counts[3]} quote_only={counts[0]} "
                    f"submit_only={counts[1]} both=0 phase_50us=" + ",".join(map(str, phases)) + "\n")

        main = old.rstrip() + "\n" + crossing
        self.assertEqual(soak.business_metrics(main)["crossings"]["quote"], "2/2")
        first = "business_core_first_1us=1/1," + "0/0," * 48 + "0/11596\n"
        last = "business_core_last_1us=0/9580," + "0/0," * 48 + "8/8\n"
        self.assertEqual(soak.business_metrics(main + first + last)["totals"]["orders"], 200000)
        for invalid in (old + first + last, main + first, main + last,
                        main + first + last.replace("8/8", "7/8"),
                        main + first.replace("0/11596", "0/11595") + last,
                        main + first.replace("1/1,", "1/0,").replace("0/11596", "0/11597") + last,
                        main + first + last.replace("0/0,", "", 1),
                        main + first + last.replace("0/0,", "0/0,0/0,", 1)):
            with self.assertRaises(ValueError):
                soak.business_metrics(invalid)

        def with_tail(line):
            if not line.startswith("route="):
                return line
            i = int(line.split()[0].split("=")[1])
            peak = 44890 if i == 12 else (12000 if i < 12 else 9000)
            index = 98924 if i == 12 else i
            submit = 2000 if i == 8 else (11700 if 9 <= i < 12 else 300)
            return (line + f" BC_p999_ns=8000 BC_p9999_ns={peak} BC_max_ns={peak}"
                    f" BC_index={index} BC_quote_ns={peak-submit} BC_submit_ns={submit}")

        full = "".join(with_tail(line) + "\n" for line in main.splitlines())
        full += "".join(split(i) for i in range(32))
        self.assertEqual(len(soak.business_metrics(full)["controller_splits"]), 32)
        with patch.dict(os.environ, GTRADER_SOAK_OWNER_LEAD_MS="1"):
            self.assertEqual(self.supervise(3072, 8192, 86430, business=full)["state"], "passed")
            self.assertEqual(self.supervise(3072, 8192, 86399, business=full)["state"], "failed")
        # Equal maxima use the earliest sample, not the lowest numbered route.
        tied = full.replace("BC_p9999_ns=12000 BC_max_ns=12000 BC_index=0 BC_quote_ns=11700",
                            "BC_p9999_ns=44890 BC_max_ns=44890 BC_index=99200 BC_quote_ns=44590")
        self.assertNotEqual(tied, full)
        self.assertEqual(soak.business_metrics(tied)["totals"]["bc_worst_index"], 98924)
        # Plausible totals can still hide a route or stage with an impossible rank.
        for invalid in (tied.replace("bc_worst_index=98924", "bc_worst_index=99200"),
                        full.replace("bc_worst_index=98924", "bc_worst_index=98956"),
                        full.replace("bc_worst_index=98924", "bc_worst_index=98925"),
                        full.replace("bc_worst_quote_ns=44590 bc_worst_submit_ns=300",
                                     "bc_worst_quote_ns=44589 bc_worst_submit_ns=301"),
                        full.replace("quote_p99_ns=3", "quote_p99_ns=10001", 1),
                        full.replace("quote_p99_ns=3", "quote_p99_ns=2521", 1),
                        full.replace("submit_p99_ns=4", "submit_p99_ns=10001", 1),
                        full.replace("BC_quote_ns=11700 BC_submit_ns=300",
                                     "BC_quote_ns=300 BC_submit_ns=11700", 1),
                        full.replace("BC_ns=2520", "BC_ns=10001", 1),
                        full.replace("p999_ns=5950", "p999_ns=10001", 1),
                        full.replace("bc_worst_quote_ns=44590", "bc_worst_quote_ns=44591"),
                        full.replace("BC_p999_ns=8000", "BC_p999_ns=11000", 1),
                        full.replace("BC_index=0 ", "BC_index=1 ", 1),
                        full.replace("BC_max_ns=12000 ", "", 1),
                        full.replace("BC_submit_ns=300", "BC_submit_ns=301", 1),
                        full + crossing, full + split(0), full.replace(split(4), ""),
                        full.replace("quote=2/2", "quote=3/2"), full.replace("both=0/0", "both=0/1"),
                        full.replace("phase_50us=1,", "phase_50us=0,", 1),
                        full.replace("slow_bc=1", "slow_bc=2", 1),
                        full.replace("queued=0", "queued=2", 1), full + "unknown_tag a=1\n",
                        full.replace("submit=1/1", "orders=1/1"),
                        full.replace("quote_only=1 submit_only=0", "quote_only=0 submit_only=1", 1)):
            with self.assertRaises(ValueError):
                soak.business_metrics(invalid)

    def test_slow_rank_boundaries(self):
        for n, rank, first_slow in ((6250, 9900, 63), (6250, 9990, 7), (6250, 9999, 1),
                                    (200000, 9900, 2000), (200000, 9999, 20)):
            with self.subTest(n=n, rank=rank):
                soak.check_bc_rank(n, first_slow - 1, rank, 10000)
                soak.check_bc_rank(n, first_slow, rank, 10001)
                with self.assertRaises(ValueError):
                    soak.check_bc_rank(n, first_slow, rank, 10000)
                with self.assertRaises(ValueError):
                    soak.check_bc_rank(n, first_slow - 1, rank, 10001)

    def test_business_day(self):
        # Synthetic boundary data for the parser only, never a duration sample.
        rows = [
            "accounts=4 strategies_per_account=2 contracts=4 routes=32 orders_per_route=6250",
            "orders=200000 slots=500000 generations=4 rate=4000 peak_accepted=4000 depth=32",
            "drain_ns=1 seal_ms=100 replay_and_reseal_ms=250",
            "p50_ns=1000 p99_ns=10000 max_ns=30000 over_1ms=0",
            "closed_day=20241128 next_day=20241129 history_rows=600001",
            "verified_external_facts=400000 verified_settlement_lines=200000",
            "verified_accounts=4 verified_positions=16 verified_orders=200000 verified_receipts=32",
            "arrival_ns=86400000000000 accepted_ns=86400000000001 elapsed_ns=86400000000002",
            "replica_rows=600028 verified_rows=600028 replica_bytes=582027160",
            "planned_bytes=6281364896 ceiling_bytes=8589934592 maxrss=10000 minor=3 major=0",
            "functional=passed performance=passed enforce_performance=1",
        ]
        for name in ("scheduled-A", "AB", "BC", "AC", "CD", "AD", "scheduled-D", "D-report"):
            rows.append(f"stage={name} n=200000 p50_ns=1000 p99_ns=10000 p999_ns=20000 max_ns=30000 over_1ms=0")
        for i in range(32):
            rows.append(f"route={i} account={10+i%4} strategy={i//16} contract={99+i//4%4} "
                        "n=6250 BC_ns=1 AC_ns=2 AD_ns=3")
        valid = "\n".join(rows)
        with patch.dict(os.environ, GTRADER_SOAK_OWNER_LEAD_MS="1"):
            report = self.supervise(3072, 8192, 86401, business=valid)
        self.assertEqual(report["state"], "passed")
        self.assertEqual(len(report["business"]["bindings"]), 32)
        with patch.dict(os.environ, GTRADER_SOAK_OWNER_LEAD_MS="45"):
            placed = valid + ("\nowner_lead_ms=45 placement=1 dedicated_feed=1 "
                              "owner_cpu=6 publisher_cpu=5 worker_cpus=2 allowed_cpus=4")
            self.assertEqual(self.supervise(3072, 8192, 86401, business=placed)["state"], "passed")
            for data in (valid, placed.replace("lead_ms=45", "lead_ms=1"),
                         placed.replace("placement=1", "placement=0"),
                         placed.replace("publisher_cpu=5", "publisher_cpu=6"),
                         placed.replace("dedicated_feed=1", "dedicated_feed=0"),
                         placed.replace("worker_cpus=2", "worker_cpus=0")):
                with self.subTest(tail=data[-105:]):
                    self.assertEqual(self.supervise(3072, 8192, 86401, business=data)["state"], "failed")
        with patch.dict(os.environ, GTRADER_SOAK_OWNER_LEAD_MS="1"):
            self.assertEqual(self.supervise(3072, 8192, 86400, business=valid)["state"], "failed")
            self.assertEqual(self.supervise(3072, 8192, 86401, business=valid.replace(
                "seal_ms=100 ", "seal_ms=900 "))["state"], "failed")
        for old, new in (("depth=32", "depth=1"), ("drain_ns=1", "drain_ns=0"),
                         ("p99_ns=10000 max_ns", "p99_ns=9999 max_ns"),
                         ("stage=AD n=200000 p50_ns=1000", "stage=AD n=200000 p50_ns=900"),
                         ("max_ns=30000 over_1ms=0\nclosed_day", "max_ns=31000 over_1ms=0\nclosed_day"),
                         ("route=31", "route=30"), ("strategy=1", "strategy=0"),
                         ("enforce_performance=1", "enforce_performance=0"),
                         ("p99_ns=10000", "p99_ns=10001"), ("stage=AC", "stage=XX"),
                         ("arrival_ns=86400000000000", "arrival_ns=50000000000"),
                         ("verified_settlement_lines=200000", ""),
                         ("replica_rows=600028", "replica_rows=600027"),
                         ("peak_accepted=4000", "peak_accepted=3999")):
            with self.subTest(old=old):
                with self.assertRaises((KeyError, ValueError)):
                    soak.business_metrics(valid.replace(old, new))
        self.assertEqual(self.supervise(3072, 8192, 86399, business=valid)["state"], "failed")
        self.assertEqual(self.supervise(3072, 8192, 86400, rc=1, business=valid)["state"], "failed")
        self.assertEqual(self.supervise(3071, 8192, 86400, business=valid)["state"], "guard_stop")
        self.assertEqual(self.supervise(3072, 8192, 86400, business="")["state"], "failed")

    @staticmethod
    def mixed_day():
        # Generated parser input, never a wall-clock duration sample.
        rows = ["setup_ns=1000"]
        rows += [f"completed={i} pending={i*7//2 + (13 if i < 200000 else 0)}"
                 for i in range(5000, 200001, 5000)]
        rows += [
            "workload_ns=86400000000000 full_day=1",
            "count=700000 pending=700000 reserved=150000 position=250000",
            "slots=500000 orders=200000 depth=32 high=32 expansions=0 failure=0 facts=700000 "
            "peak_open=64 peak_cancel=150000 online_release=0 peak_reserved=150024 "
            "source_in_window=200000 venue_in_window=200000 report_in_window=200000 drain_ns=0 "
            "total_p50=500 total=1000,5250000,6000000,1339",
            "reconciled=200000 remaining=300000 cold_reserved=0",
            "cold_ns=1000 confirmed_residual=150000",
            "stored=700000 post_close_pending=0 catchup_ns=2000",
            "reopened_facts=700000 duplicate_claim_rejected=1 reopen_ns=3000",
        ]
        return "\n".join(rows) + "\n"

    def test_mixed_day(self):
        data = self.mixed_day()
        report = self.supervise(3072, 8192, 86401, mixed=data)
        self.assertEqual(report["state"], "passed")
        self.assertEqual(report["binary_sha256"], hashlib.sha256(b"original").hexdigest())
        self.assertEqual(report["workload"], "mixed32")
        self.assertEqual(len(report["mixed32"]["checkpoints"]), 40)
        self.assertEqual(report["mixed32"]["totals"]["reopened_facts"], 700000)
        self.assertEqual(report["mixed32"]["totals"]["total"], [1000, 5250000, 6000000, 1339])
        self.assertEqual(self.supervise(3072, 8192, 86399, mixed=data)["state"], "failed")
        self.assertEqual(self.supervise(3072, 8192, 86401, rc=1, mixed=data)["state"], "failed")
        self.assertEqual(self.supervise(3071, 8192, 86401, mixed=data)["state"], "guard_stop")
        self.assertEqual(self.supervise(3072, 8192, 87119, mixed=data, finish=87120.5)["state"],
                         "guard_stop")
        self.assertEqual(self.supervise(3072, 8192, 86401, mixed=data[:-1])["state"], "failed")
        future = data.replace("workload_ns=86400000000000", "workload_ns=86402000000000")
        self.assertEqual(self.supervise(3072, 8192, 86401, mixed=future)["state"], "failed")

    def test_mixed_evidence(self):
        data = self.mixed_day()
        for old, new in (("completed=5000 pending=17513\n", ""),
                         ("completed=10000", "completed=5000"),
                         ("pending=17513", "pending=17499"),
                         ("pending=17513", "pending=700000"),
                         ("completed=200000 pending=700000", "completed=200000 pending=700001"),
                         ("full_day=1", "full_day=0"),
                         ("workload_ns=86400000000000", "workload_ns=86399999999999"),
                         ("orders=200000", "orders=200000 functional_only=1"),
                         ("expansions=0", "expansions=1"),
                         ("high=32", "high=33"),
                         ("peak_open=64", "peak_open=65"),
                         ("reconciled=200000", "reconciled=199999"),
                         ("reserved=150000", "reserved=0"),
                         ("position=250000", "position=249999"),
                         ("cold_reserved=0", "cold_reserved=1"),
                         ("failure=0", "failure=1"),
                         ("remaining=300000", "remaining=0"),
                         ("stored=700000", ""),
                         ("stored=700000", "stored=699999"),
                         ("post_close_pending=0", "post_close_pending=1"),
                         ("reopened_facts=700000", "reopened_facts=699999"),
                         ("duplicate_claim_rejected=1", "duplicate_claim_rejected=0"),
                         ("orders=200000", "orders=1 orders=200000"),
                         ("orders=200000", "orders=1\norders=200000"),
                         ("setup_ns=1000", "receive=2 index=93 age_ns=112840417"),
                         ("setup_ns=1000", "route=12 index=135999 age_ns=58513833 wait_ns=57813208")):
            with self.subTest(old=old, new=new):
                with self.assertRaises((KeyError, ValueError)):
                    soak.mixed_metrics(data.replace(old, new, 1))

    def test_mixed_checkpoint_includes_only_issued_commands_after_the_final_report(self):
        data = self.mixed_day()
        # A complete group of four adds six commands. The last two
        # submissions are visible to the receiver only with their cancels.
        for pending in (17500, 17501, 17502, 17504, 17506, 17546):
            with self.subTest(pending=pending):
                result = soak.mixed_metrics(data.replace("pending=17513", f"pending={pending}"))
                self.assertEqual(result["checkpoints"][0]["pending"], pending)
        for pending in (17503, 17505, 17547, 17548, 17564):
            with self.subTest(pending=pending):
                with self.assertRaises(ValueError):
                    soak.mixed_metrics(data.replace("pending=17513", f"pending={pending}"))

        # Thirteen queued commands require nine later orders plus the one
        # whose final report triggered the checkpoint.
        smaller = (data.replace("high=32", "high=10").replace("peak_open=64", "peak_open=20")
                   .replace("peak_reserved=150024", "peak_reserved=150006"))
        self.assertEqual(soak.mixed_metrics(smaller)["totals"]["high"], 10)
        with self.assertRaises(ValueError):
            soak.mixed_metrics(smaller.replace("high=10", "high=9").replace("peak_open=20", "peak_open=18"))

    def test_mixed_rejects_impossible_risk_and_timing(self):
        data = self.mixed_day()
        for old, new in (("peak_open=64", "peak_open=1"),
                         ("peak_open=64", "peak_open=62"),
                         ("peak_reserved=150024", "peak_reserved=0"),
                         ("peak_reserved=150024", "peak_reserved=150065"),
                         ("source_in_window=200000", "source_in_window=200001"),
                         ("venue_in_window=200000", "venue_in_window=199999"),
                         ("report_in_window=200000", "report_in_window=-1"),
                         ("drain_ns=0", "drain_ns=-1"),
                         ("drain_ns=0", "drain_ns=1"),
                         ("catchup_ns=2000", "catchup_ns=-1"),
                         ("total=1000,5250000,6000000,1339", "total=1000,7000000,6000000,1339")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                soak.mixed_metrics(data.replace(old, new))

    def test_mixed_allows_reports_draining_after_the_window(self):
        data = (self.mixed_day().replace("report_in_window=200000 drain_ns=0",
                                        "report_in_window=199999 drain_ns=100")
                .replace("total=1000,5250000,6000000,1339", "total=1000,5250000,863750100,1340"))
        with self.assertRaises(ValueError):
            soak.mixed_metrics(data)
        delayed = data.replace("workload_ns=86400000000000", "workload_ns=86400000000100")
        self.assertEqual(soak.mixed_metrics(delayed)["totals"]["drain_ns"], 100)
        boundary = data.replace("drain_ns=100", "drain_ns=0").replace("863750100", "863750000")
        self.assertEqual(soak.mixed_metrics(boundary)["totals"]["report_in_window"], 199999)

    def test_mixed_window_and_final_report_must_agree(self):
        day = self.mixed_day()
        for reports in (199999, 0):
            bad = day.replace("report_in_window=200000", f"report_in_window={reports}")
            self.assertEqual(self.supervise(3072, 8192, 86401, mixed=bad)["state"], "failed")

        # Last two due times are 2 and 1 sparse intervals before the cutoff.
        boundary = (day.replace("report_in_window=200000", "report_in_window=199998")
                    .replace("total=1000,5250000,6000000,1339", "total=1000,5250000,1727500000,1341"))
        self.assertEqual(soak.mixed_metrics(boundary)["totals"]["report_in_window"], 199998)
        for old, new in (("1727500000,1341", "1727499999,1341"),
                         ("1727500000,1341", "1727500000,1340"),
                         ("source_in_window=200000 venue_in_window=200000",
                          "source_in_window=199999 venue_in_window=199999")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                soak.mixed_metrics(boundary.replace(old, new))
        for outside in (32, 33):
            tail = (boundary.replace("report_in_window=199998", f"report_in_window={200000-outside}")
                    .replace("1727500000,1341", f"{outside*863750000},{1339+outside}"))
            if outside == 32:
                self.assertEqual(soak.mixed_metrics(tail)["totals"]["report_in_window"], 199968)
            else:
                with self.assertRaises(ValueError):
                    soak.mixed_metrics(tail)
        drained = (day.replace("report_in_window=200000 drain_ns=0",
                               "report_in_window=199999 drain_ns=1")
                   .replace("86400000000000", "86400000000001")
                   .replace("6000000,1339", "863750000,1340"))
        with self.assertRaises(ValueError):
            soak.mixed_metrics(drained)

    def test_mixed_slow_counts_match_sorted_latency_ranks(self):
        for slow in (1999, 2000):
            for p99 in (999999, 1000000):
                data = self.mixed_day().replace("1000,5250000,6000000,1339",
                                                f"{p99},5250000,6000000,{slow}")
                with self.subTest(p99=p99, slow=slow):
                    if (slow == 2000) != (p99 == 1000000):
                        with self.assertRaises(ValueError):
                            soak.mixed_metrics(data)
                    else:
                        self.assertEqual(soak.mixed_metrics(data)["totals"]["total"][3], slow)

    def test_mixed_fixed_pauses_and_flight_limit(self):
        day = self.mixed_day()
        # Even with no scheduling overhead, injected pauses delay later
        # reports in the same burst. A slow tail adds distinct samples.
        for old, new in (("total_p50=500", "total_p50=1001"),
                         ("total_p50=500", ""),
                         ("5250000", "5249999"),
                         ("6000000,1339", "5999999,1339"),
                         ("6000000,1339", "6000000,1338"),
                         ("6000000,1339", "27690000001,1339"),
                         ("1000,5250000,6000000,1339", "1000,2000,3000,0")):
            with self.subTest(new=new):
                report = self.supervise(3072, 8192, 86401, mixed=day.replace(old, new))
                self.assertEqual(report["state"], "failed")
        limit = day.replace("6000000,1339", "27690000000,1339")
        self.assertEqual(soak.mixed_metrics(limit)["totals"]["total"][2], 27690000000)

    def test_mixed_serial_phases_fit_observed_lifetime(self):
        day = self.mixed_day()
        # One second beyond the offer window includes all four cold phases.
        exact = day.replace("reopen_ns=3000", "reopen_ns=999996000")
        self.assertEqual(self.supervise(3072, 8192, 86401, mixed=exact)["state"], "passed")
        for field in ("setup_ns=1000", "cold_ns=1000", "catchup_ns=2000", "reopen_ns=3000"):
            name = field.split("=")[0]
            for bad in ("", name + "=1000000000", name + "=87121000000000"):
                with self.subTest(field=field, bad=bad):
                    report = self.supervise(3072, 8192, 86401, mixed=day.replace(field, bad))
                    self.assertEqual(report["state"], "failed")
                    self.assertIn("validation_error", report)

    def test_mixed_guard_partial_progress(self):
        output = "completed=5000 pending=17513\ncompleted=10000 pending=350"
        report = self.supervise(3071, 8192, 100, -9, mixed=output)
        self.assertEqual(report["state"], "guard_stop")
        self.assertEqual((report["completed"], report["pending"]), (5000, 17513))
        diagnostic = "receive=2 index=93 age_ns=112840417\nAssertion failed\n"
        report = self.supervise(3072, 8192, 120, -6, mixed=diagnostic)
        self.assertEqual(report["state"], "failed")
        self.assertIn(diagnostic, report["output"])
        self.assertEqual(report["last_rejection"], dict(receive=2, index=93, age_ns=112840417))

    def test_low_free(self):
        r = self.supervise(3071, 23060, 22734, -9)
        self.assertEqual(r["state"], "guard_stop")
        self.assertEqual(r["guard_reasons"], ["low_free"])
        self.assertEqual((r["guard_free_mib"], r["guard_available_mib"]), (3071, 23060))
        self.assertEqual(r["guard_elapsed_seconds"], 22734)
        self.assertEqual((r["cgroup_margin_mib"], r["completed"]), (9001, 200000))

    def test_cgroup_margin(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "123").mkdir()
            group = root / "123/cgroup"
            group.write_text("0::/parent/leaf\n")
            leaf = root / "parent/leaf"
            leaf.mkdir(parents=True)
            (leaf / "memory.max").write_text("max")
            (leaf.parent / "memory.max").write_text(str(32 << 20))
            (leaf.parent / "memory.current").write_text(str(17 << 20))
            self.assertEqual(soak.cgroup_headroom(123, root, root), 15)
            (leaf / "memory.max").write_text(str(64 << 20))
            (leaf / "memory.current").write_text(str(48 << 20))
            self.assertEqual(soak.cgroup_headroom(123, root, root), 15)
            (leaf / "memory.current").write_text(str(60 << 20))
            self.assertEqual(soak.cgroup_headroom(123, root, root), 4)
            group.write_text("8:memory:/\n")
            (root / "memory").mkdir()
            (root / "memory/memory.limit_in_bytes").write_text(str(2**63-4096))
            self.assertIsNone(soak.cgroup_headroom(123, root, root))
            (root / "memory/memory.limit_in_bytes").write_text(str(64 << 20))
            (root / "memory/memory.usage_in_bytes").write_text(str(42 << 20))
            self.assertEqual(soak.cgroup_headroom(123, root, root), 22)

    def test_time_spent_writing_summary_cannot_complete_a_short_day(self):
        result = self.supervise(3072, 8192, 86398, finish=86399.99, published=86400)
        self.assertEqual(result["state"], "failed")
        self.assertEqual(result["child_elapsed_seconds"], 86399.99)

    def test_guard_wins_even_if_child_just_exited_successfully(self):
        r = self.supervise(3071, 8191, 87121)
        self.assertEqual(r["state"], "guard_stop")
        self.assertEqual(r["guard_reasons"], ["low_available", "low_free", "timeout"])

    def test_boundaries_and_final_checks(self):
        self.assertEqual(self.supervise(3072, 8192, 86400, position=200000)["state"], "failed")
        self.assertEqual(self.supervise(3072, 8192, 86400, working=0)["state"], "failed")
        self.assertEqual(self.supervise(3072, 8192, 86400, reopened=0)["state"], "failed")
        self.assertEqual(self.supervise(3072, 8192, 87120)["state"], "passed")
        self.assertEqual(self.supervise(3072, 8192, 86399)["state"], "failed")
        self.assertEqual(self.supervise(3072, 8192, 86400, count=199999)["state"], "failed")
        self.assertEqual(self.supervise(3072, 8192, 86400, rc=1)["state"], "failed")


if __name__ == "__main__":
    unittest.main()
