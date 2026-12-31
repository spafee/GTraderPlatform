import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from compare_counter_clock import baseline, compare, main, verify_cadence, workloads


def windows(first, last):
    return first + "," + 18 * "0/0," + last


def cadence(kind, n):
    return (f"core_cadence={kind} n={n} lag5=0 lag10={max(n-1, 0)} lag15=0 "
            f"fold_10000000={n} fold_10000225={n}")


CPU = "allowed_cpus=4 placement=1 owner_cpu=3"
IDLE = [CPU, "idle_clock_ns=5000000001 n=100 over_budget=3 max_ns=17000",
        "idle_core_phase=0/50,1/1,0/47,2/2",
        "idle_core_over_10us_by_phase_50us=" + windows("1/51", "2/49"),
        cadence("idle", 3)]


def report(bindings):
    n = 200000 // bindings
    rows = [CPU, f"application_stage=BC n=200000 budget_ns=10000 over_budget={bindings}",
            "application_core_over_10us_by_phase_50us=" + windows(f"0/{200000-bindings}",
                                                                f"{bindings}/{bindings}"),
            cadence("bc", bindings)]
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
                                     (2, "5/5", "4/5"), (4, "1/1", "2/1"), (4, "39999", "39998"),
                                     (4, "1/1", "0/1"), (5, "10000", "10001")]:
            bad = good.copy()
            bad[index] = bad[index].replace(before, after)
            invalid.append(bad)
        for lines in invalid:
            with self.assertRaises(ValueError):
                list(compare(lines, 5, baseline(IDLE)))

    def test_binding_pressure(self):
        for bindings in (5, 16):
            n = 200000 // bindings
            rows = report(bindings)
            for k in range(bindings):
                rows += [f"binding_tail={k} stage=AB n={n} budget_ns=50000 over_budget=1",
                         f"binding_tail={k} stage=AC n={n} budget_ns=50000 over_budget=2",
                         f"binding_pressure={k} bc_by_late_ab=1/{n-3},0/1,0/2,0/0 "
                         f"overlap=0/2 ac_before=1 ac_during=1 phase_50us=" + windows(f"0/{n-1}", "1/1")]

            def audit(lines):
                return list(compare(lines, bindings, baseline(IDLE)))

            with self.assertRaises(ValueError):
                list(compare(report(bindings), bindings, baseline(IDLE), require_pressure=True))
            self.assertEqual(audit(rows), audit(report(bindings)))
            last = rows[-1]
            for bad in (rows[:-1], rows + [last], rows[:-3] + [last], rows + [rows[-2]],
                        rows[:-1] + [last.replace("overlap=0/2", "overlap=2/2")],
                        rows[:-1] + [last.replace("overlap=0/2", f"overlap=0/{n}")],
                        rows[:-1] + [last.replace("ac_before=1", "ac_before=0")],
                        rows[:-1] + [last.replace("ac_during=1", "ac_during=0")],
                        rows[:-1] + [last.replace("ac_during=1", "ac_during=-1")],
                        rows[:-1] + [last.replace("ab=1/", "ab=0/")],
                        rows[:-1] + [last.replace("0/1,0/2", "0/3,0/0")],
                        rows[:-1] + [last.replace(f"0/{n-1},0/0", f"0/{n-2},0/1")],
                        rows[:-1] + [last.replace(",1/1", ",0/1")]):
                with self.subTest(last=bad[-1]), self.assertRaises(ValueError):
                    audit(bad)

    def test_microsecond_counts_on_both_sides(self):
        def bins(size, first=0):
            return ",".join(map(str, [first] + [0] * (size - 1)))

        def row(kind, n):
            leading = int(kind == "idle")
            last = n - leading
            text = (f"core_short_cadence={kind} n={n} lag1=0 lag2=0 lag4=0 "
                    f"slow_990_999us={bins(10, last)} slow_0_49us={bins(50, leading)} "
                    f"slow_950_989us={bins(40)}")
            if kind == "bc":
                text += (f" total_990_999us={bins(10, last)} total_0_49us={bins(50, 200000-n)} "
                         f"total_950_989us={bins(40)}")
            return text

        idle, bc = row("idle", 3), row("bc", 5)
        control = baseline(IDLE + [idle], require_edges=True)
        self.assertEqual(len(list(compare(report(5) + [bc], 5, control, require_edges=True))), 5)
        # Keep every 50 us count but remove one required crossing.
        noncrossing = [s.replace("0/47,2/2", "1/48,1/1") for s in IDLE]
        with self.assertRaisesRegex(ValueError, "missing millisecond crossings"):
            baseline(noncrossing + [idle], require_edges=True)
        for tail in ([], [idle, idle], [idle + " total_0_49us=" + bins(50)],
                     [idle.replace("slow_0_49us=1", "slow_0_49us=0")]):
            with self.assertRaises(ValueError):
                baseline(IDLE + tail, require_edges=True)
        for tail in ([], [bc, bc], [bc + " n=5"], [bc.replace("lag4=0", "lag4=5")],
                     [bc.replace("n=5", "n=6")], [bc.replace("=bc", "=idle")],
                     [bc.replace("0_49us=199995", "0_49us=199994")],
                     [bc.replace("slow_990_999us=5,0", "slow_990_999us=4,1")],
                     [bc.replace("slow_950_989us=0,", "slow_950_989us=")],
                     [bc.replace("slow_0_49us=0", "slow_0_49us=-1")]):
            with self.subTest(tail=tail), self.assertRaises(ValueError):
                list(compare(report(5) + tail, 5, control, require_edges=True))

    def test_incomplete_control(self):
        for before, after in [("5000000001", "4999999999"), ("n=100", "n=101"),
                              ("1/51", "1/52"), ("2/2", "2/1")]:
            with self.assertRaises(ValueError):
                baseline([row.replace(before, after) for row in IDLE])

    def test_cadence_matches_the_complete_slow_sample(self):
        for n in (0, 1, 2):
            verify_cadence([cadence("bc", n)], "bc", n)
        for lines, n, check in [(IDLE, 3, baseline),
                                (report(5), 5, lambda x: list(compare(x, 5, baseline(IDLE))))]:
            row, = [line for line in lines if line.startswith("core_cadence=")]
            rest = [line for line in lines if line != row]
            for bad in ([], [row, row], [row + " lag5=0"], [row.replace(" lag5=0", "")],
                        [row.replace("core_cadence=", "core_cadence=other")],
                        [row.replace(f" n={n}", f" n={n+1}")], [row.replace("lag5=0", "lag5=-1")],
                        [row.replace("lag15=0", "lag15=+0")], [row.replace("lag5=0", "lag5=NaN")],
                        [row.replace(f"10000000={n}", "10000000=0")],
                        [row.replace(f"10000225={n}", f"10000225={n+1}")]):
                with self.subTest(row=row, bad=bad), self.assertRaises(ValueError):
                    check(rest + bad)
        for n in (0, 1, 5):
            bad = cadence("bc", n).replace("lag5=0", f"lag5={max(1, n)}")
            with self.assertRaises(ValueError):
                verify_cadence([bad], "bc", n)


if __name__ == "__main__":
    unittest.main()
