import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from compare_counter_clock import baseline, compare, main, workloads


def windows(first, last):
    return first + "," + 18 * "0/0," + last


CPU = "allowed_cpus=4 placement=1 owner_cpu=3"
IDLE = [CPU, "idle_clock_ns=5000000001 n=100 over_budget=3 max_ns=17000",
        "idle_core_phase=0/50,1/1,0/47,2/2",
        "idle_core_over_10us_by_phase_50us=" + windows("1/51", "2/49")]


def report(bindings):
    n = 200000 // bindings
    rows = [CPU, f"application_stage=BC n=200000 budget_ns=10000 over_budget={bindings}",
            "application_core_over_10us_by_phase_50us=" + windows(f"0/{200000-bindings}",
                                                                f"{bindings}/{bindings}")]
    for k in range(bindings):
        rows += [f"binding_core_phase={k} over_total=0/{n-1},0/0,0/0,1/1",
                 f"binding_tail={k} stage=BC n={n} budget_ns=10000 over_budget=1"]
    return rows


class ClockComparisonTest(unittest.TestCase):
    def test_all_counter_loads_and_missing_log(self):
        with tempfile.TemporaryDirectory() as folder, contextlib.redirect_stdout(io.StringIO()) as out:
            path = Path(folder)
            (path / "idle-clock").write_text("\n".join(IDLE))
            for name, n in workloads():
                (path / name).write_text("\n".join(report(n)))
            self.assertEqual(main(path), 0)
            self.assertEqual(len(out.getvalue().splitlines()), 98)
            self.assertIn("binding=15 bc_vs_idle=0/12499:0/50,0/0:1/1,0/0:0/47,1/1:2/2", out.getvalue())
            (path / "amend-results").unlink()
            (path / "normal-1").write_text("counter_load_begin protocols=5")
            out.truncate(0)
            out.seek(0)
            with contextlib.redirect_stderr(io.StringIO()) as errors:
                self.assertNotEqual(main(path), 0)
                self.assertIn("amend-results: comparison unavailable", errors.getvalue())
                self.assertIn("normal-1: comparison unavailable", errors.getvalue())
                self.assertIn("Complete workloads: 11, unavailable: 2", errors.getvalue())
                self.assertIn("clock_control=contention-2 binding=15 ", out.getvalue())
                self.assertEqual(len(out.getvalue().splitlines()), 88)
                (path / "idle-clock").unlink()
                self.assertNotEqual(main(path), 0)
                self.assertIn("idle-clock: control unavailable", errors.getvalue())

    def test_invalid_bindings_and_counts(self):
        good = report(5)
        invalid = [good[:-2], good + good[-2:], good + good[-1:],
                   good + [good[-1].replace("tail=4", "tail=5")]]
        for index, before, after in [(0, "owner_cpu=3", "owner_cpu=1"), (1, "200000", "199999"),
                                     (2, "5/5", "4/5"), (3, "1/1", "2/1"), (3, "39999", "39998"),
                                     (3, "1/1", "0/1"), (4, "10000", "10001")]:
            bad = good.copy()
            bad[index] = bad[index].replace(before, after)
            invalid.append(bad)
        for lines in invalid:
            with self.assertRaises(ValueError):
                list(compare(lines, 5, baseline(IDLE)))

    def test_incomplete_control(self):
        for before, after in [("5000000001", "4999999999"), ("n=100", "n=101"),
                              ("1/51", "1/52"), ("2/2", "2/1")]:
            with self.assertRaises(ValueError):
                baseline([row.replace(before, after) for row in IDLE])


if __name__ == "__main__":
    unittest.main()
