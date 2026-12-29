"""Portable checks of the offline mirror evidence. No host configuration."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import offline_sidecar_limits as probe


class MirrorLimits(unittest.TestCase):
    def setUp(self):
        self.row = dict(
            mirror_cpu=5, device="8:2", seconds=14.5,
            trade=("mirror_cpu=5\ncount=70000 pending=70000 reserved=15000 position=25000\n"
                   "slots=20000 orders=20000 depth=32 high=32 failure=0 facts=70000 "
                   "source_in_window=20000 venue_in_window=20000 report_in_window=19999 "
                   "drain_ns=20000 total=900,1000,1200,0\ncold_ns=100 confirmed_residual=15000\n"
                   "reconciled=20000 remaining=0 cold_reserved=0\n"),
            sink="verified=70000 bytes=12880000\n",
            cpu_max="25000 100000\n", cpu_stat="usage_usec 300\nnr_throttled 2\n",
            io_max="8:2 rbps=max wbps=1048576 riops=max wiops=max\n",
            io_stat="8:1 wbytes=15000000\n8:2 rbytes=0 wbytes=12880896 wios=123\n",
            qdisc=("qdisc tbf 1: root refcnt 2 rate 8Mbit burst 128Kb lat 250ms\n"
                   " Sent 13000000 bytes 205 pkt (dropped 0, overlimits 18 requeues 0)\n"),
        )

    def test_isolated_and_combined(self):
        for mode in probe.MODES:
            row = self.row.copy()
            if mode not in ("cpu", "joint"):
                row.update(cpu_max="max 100000", cpu_stat="nr_throttled 0")
            if mode not in ("disk", "joint"):
                row.update(io_max="", io_stat="")
            if mode not in ("network", "joint"):
                row.update(qdisc="")
            probe.check(mode, row)

    def test_transfer_needs_full_live_accounting_and_readback(self):
        for key, old, new in (
                ("trade", "mirror_cpu=5", "mirror_cpu=4"),
                ("trade", "failure=0", "failure=100"),
                ("trade", "orders=20000", "orders=20000 functional_only=1"),
                ("trade", "position=25000", "position=25000 position=0"),
                ("trade", "cold_reserved=0", "cold_reserved=1"),
                ("trade", "reconciled=20000", "reconciled=19999"),
                ("trade", "confirmed_residual=15000", "confirmed_residual=14999"),
                ("trade", "report_in_window=19999", "report_in_window=20001"),
                ("sink", "verified=70000", "verified=7000"),
                ("sink", "bytes=12880000", "bytes=12879999")):
            with self.subTest(key=key, old=old), self.assertRaises(ValueError):
                probe.check("joint", dict(self.row, **{key: self.row[key].replace(old, new)}))

    def test_limits_must_take_effect_on_the_selected_path(self):
        for key, value in (
                ("cpu_max", "max 100000"), ("cpu_stat", "usage_usec 300\nnr_throttled 0"),
                ("cpu_stat", "usage_usec 9999999\nnr_throttled 5"), ("seconds", 5),
                ("io_max", "8:1 wbps=1048576"), ("io_max", "8:2 wbps=max"),
                ("io_stat", "8:1 wbytes=12880896\n8:2 wbytes=4096"),
                ("qdisc", self.row["qdisc"].replace("tbf", "fq")),
                ("qdisc", self.row["qdisc"].replace("8Mbit", "80Mbit")),
                ("qdisc", self.row["qdisc"].replace("dropped 0", "dropped 1")),
                ("qdisc", self.row["qdisc"].replace("overlimits 18", "overlimits 0")),
                ("qdisc", self.row["qdisc"].replace("13000000", "12000000"))):
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                probe.check("joint", dict(self.row, **{key: value}))

    def test_joint_is_not_a_valid_control(self):
        for mode in ("baseline", "disk", "cpu", "network"):
            with self.subTest(mode=mode), self.assertRaises(ValueError):
                probe.check(mode, self.row)

    def test_target_cgroup_cannot_silently_change_affinity(self):
        with tempfile.TemporaryDirectory() as work, \
                patch.object(probe.os, "sched_setaffinity", create=True), \
                patch.object(probe.os, "sched_getaffinity", create=True) as affinity:
            member = Path(work) / "cgroup.procs"
            affinity.side_effect = lambda _: {1} if member.exists() else {5}
            with self.assertRaisesRegex(RuntimeError, "CPU affinity"):
                probe.bind({5}, Path(work))

    def test_namespace_failure_cannot_change_host_network(self):
        with patch.object(probe.os, "stat"), \
                patch.object(probe.os, "unshare", create=True, side_effect=PermissionError), \
                patch.object(probe.os, "CLONE_NEWNET", 1, create=True), \
                patch.object(probe.subprocess, "run") as run:
            with self.assertRaises(PermissionError):
                probe.isolate_network()
            run.assert_not_called()

    def test_namespace_identity_must_change(self):
        with patch.object(probe.os, "stat"), \
                patch.object(probe.os, "unshare", create=True), \
                patch.object(probe.os, "CLONE_NEWNET", 1, create=True), \
                patch.object(probe.subprocess, "run") as run:
            with self.assertRaises(RuntimeError):
                probe.isolate_network()
            run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
