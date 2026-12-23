"""Exercise the supervisor without spawning a trading process or sleeping."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import run_daily_soak as soak


class GuardTest(unittest.TestCase):
    def supervise(self, free, available, seconds, rc=0, count=200000):
        initial = dict(MemTotal=65536, MemAvailable=32000, MemFree=8192)
        current = dict(MemAvailable=available, MemFree=free)
        child = Mock(pid=123, returncode=rc)
        child.poll.side_effect = [None, rc, rc]
        child.wait.return_value = rc

        def launch(*args, stdout, **kwargs):
            stdout.write(f"completed=200000 pending=400000\ncount={count}\n".encode())
            stdout.flush()
            return child

        with tempfile.TemporaryDirectory() as root, patch.object(soak, "resource"), \
                patch.object(soak.os, "nice"), patch.object(soak.subprocess, "Popen", launch), \
                patch.object(soak, "memory", side_effect=[initial, current]), \
                patch.object(soak, "time") as clock:
            clock.monotonic.side_effect = [0] + [seconds] * 6
            clock.strftime.return_value = "test"
            soak.resource.getrusage.return_value.ru_maxrss = 1234
            summary = Path(root) / "summary.json"
            status = soak.run(Path("unused"), Path("unused"), summary)
            report = json.loads(summary.read_text())
            self.assertEqual(status == 0, report["state"] == "passed")
            return report

    def test_low_free(self):
        r = self.supervise(3071, 23060, 22734, -9)
        self.assertEqual(r["state"], "guard_stop")
        self.assertEqual(r["guard_reasons"], ["low_free"])
        self.assertEqual((r["guard_free_mib"], r["guard_available_mib"]), (3071, 23060))
        self.assertEqual(r["guard_elapsed_seconds"], 22734)

    def test_guard_wins_even_if_child_just_exited_successfully(self):
        r = self.supervise(3071, 8191, 87121)
        self.assertEqual(r["state"], "guard_stop")
        self.assertEqual(r["guard_reasons"], ["low_available", "low_free", "timeout"])

    def test_boundaries_and_final_checks(self):
        self.assertEqual(self.supervise(3072, 8192, 87120)["state"], "passed")
        self.assertEqual(self.supervise(3072, 8192, 86399)["state"], "failed")
        self.assertEqual(self.supervise(3072, 8192, 86400, count=199999)["state"], "failed")
        self.assertEqual(self.supervise(3072, 8192, 86400, rc=1)["state"], "failed")


if __name__ == "__main__":
    unittest.main()
