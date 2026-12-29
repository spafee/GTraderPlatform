"""Counter acceptance must account for each binding and the complete workload."""
import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_counter_acceptance import check, main, workloads


# Independent of the implementation's enumeration and thresholds.
EXPECTED = {
    "counter-results": 5, "amend-results": 5, "mixed-results": 5, "depth-results": 16,
    "joint-results": 5, "normal-1": 5, "amend-1": 5, "mixed-1": 5, "contention-1": 16,
    "normal-2": 5, "amend-2": 5, "mixed-2": 5, "contention-2": 16,
}
LIMITS = {"BC": 10000, "AC": 50000, "AD": 100000}


def report(count, miss=None):
    n = 200000 // count
    rows = ["application_stage=AB n=200000 p99_ns=70000 budget_ns=50000 over_budget=3000"]
    for stage, limit in LIMITS.items():
        over = n // 100 if stage == miss else 0
        rows.append(f"application_stage={stage} n=200000 p99_ns={limit} budget_ns={limit} over_budget={over}")
    for k in range(count):
        values = []
        missed = miss and k == count - 1
        for stage, limit in LIMITS.items():
            slow = missed and stage == miss
            value = limit + int(bool(slow))
            values.append(f"{stage}_ns={value}")
            rows.append(f"binding_tail={k} stage={stage} n={n} p99_ns={value} "
                        f"budget_ns={limit} over_budget={n // 100 if slow else 0}")
        rows.append(f"application_route={k} n={n} {' '.join(values)} "
                    f"route_performance={'missed' if missed else 'passed'}")
    result = "missed" if miss else "passed"
    rows.append(f"binding_count={count} binding_gate={result}")
    rows.append("application_orders=200000 slots=500000 peak_accepted=4000 accepted_ns=50999999999 "
                f"application_functional=passed performance={result} enforce_performance=1")
    return rows


class CounterAcceptanceTest(unittest.TestCase):
    def test_all_expected_logs_and_continue_after_failure(self):
        self.assertCountEqual(workloads(), EXPECTED.items())
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            for name, count in EXPECTED.items():
                (path / name).write_text("\n".join(report(count)))
            with contextlib.redirect_stdout(io.StringIO()) as out:
                self.assertEqual(main(path), 0)
                self.assertIn("reported_bindings=98", out.getvalue())
            (path / "counter-results").unlink()
            (path / "amend-results").write_text("incomplete")
            (path / "contention-2").write_text("\n".join(report(16, "AC")))
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                self.assertEqual(main(path), 1)
                self.assertIn("counter-results", err.getvalue())
                self.assertIn("amend-results", err.getvalue())
                self.assertIn("contention-2", out.getvalue())
                self.assertIn("AC=50001@15", out.getvalue())
                self.assertIn("failed=1 unavailable=2", out.getvalue())

    def test_one_binding_missed_even_if_totals_claim_success(self):
        for count in (5, 16):
            for stage in LIMITS:
                with self.subTest(count=count, stage=stage):
                    rows = report(count, stage)
                    self.assertTrue(check(rows, count)[1])
                    self.assertTrue(check([row.replace("missed", "passed") for row in rows], count)[1])

    def test_p99_at_budget_requires_fewer_than_one_percent_over(self):
        for count in (5, 16):
            cutoff = 200000 // count // 100
            for over in (cutoff - 1, cutoff):
                rows = report(count)
                for i, row in enumerate(rows):
                    if "stage=BC " in row:
                        total = over * count if row.startswith("application_stage") else over
                        rows[i] = row.replace("over_budget=0", f"over_budget={total}")
                self.assertEqual(bool(check(rows, count)[1]), over == cutoff)

    def test_reject_missing_duplicate_or_wrong_binding(self):
        rows = report(5)
        for stem in ("binding_tail=2 stage=AC", "binding_tail=3 stage=AD", "application_stage=BC",
                     "application_route=4 ", "application_orders=", "binding_count="):
            row = next(line for line in rows if line.startswith(stem))
            for broken in ([line for line in rows if line != row], rows + [row]):
                with self.subTest(stem=stem), self.assertRaises(ValueError):
                    check(broken, 5)
        for replacement in ("binding_tail=1", "binding_tail=5"):
            with self.assertRaises(ValueError):
                check([line.replace("binding_tail=0", replacement) for line in rows], 5)
        with self.assertRaises(ValueError):
            check(rows[:-1] + [rows[-1] + " performance=missed"], 5)

    def test_reject_inconsistent_evidence_and_failed_summary(self):
        for old, new in [
            ("n=40000", "n=40001"), ("stage=BC n=200000", "stage=BC n=199999"),
            ("budget_ns=10000 ", "budget_ns=20000 "), ("BC_ns=10000", "BC_ns=9999"),
            ("p99_ns=50000", "p99_ns=50001"), ("over_budget=0", "over_budget=1"),
            ("route_performance=passed", "route_performance=missed"),
            ("binding_gate=passed", "binding_gate=missed"), ("binding_count=5", "binding_count=4"),
            ("peak_accepted=4000", "peak_accepted=3999"), ("accepted_ns=50999999999", "accepted_ns=51000000000"),
            ("application_orders=200000", "application_orders=199999"), ("slots=500000", "slots=499999"),
            ("application_functional=passed", "application_functional=failed"),
            (" performance=passed", " performance=missed"), ("enforce_performance=1", "enforce_performance=0"),
        ]:
            with self.subTest(old=old):
                rows = report(5)
                index = next(i for i, row in enumerate(rows) if old in row)
                rows[index] = rows[index].replace(old, new)
                self.assertTrue(check(rows, 5)[1])


if __name__ == "__main__":
    unittest.main()
