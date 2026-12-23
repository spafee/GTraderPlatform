"""Check deadline and refusal accounting with a serial driver."""
import csv
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from pressure import check
from verify import Meta, Tick


class PressureTest(unittest.TestCase):
    def test_deadline_excludes_equal_completion_and_refusal_cost(self):
        with TemporaryDirectory() as tmp:
            path = Path(tmp) / "control.csv"
            with path.open("w", newline="") as stream:
                writer = csv.writer(stream)
                writer.writerow(Meta._fields)
                writer.writerow(("normal", 10000, 0, 0, 4099, 4095, 1024, 1, 4, 1268, 40000))
                writer.writerow(Tick._fields)
                writer.writerows([
                    (1, 0, 0, 3000, 1, 0, 2, 4, 4094, 3000),
                    (2, 10000, 10000, 11000, 1, 0, 2, 0, 4097, 11000),
                    (3, 20000, 20000, 30000, 2, 0, 4, 4, 4092, 30000),
                ])
            row = check(path, "normal", 4095, 10000, 3)
            self.assertEqual((row["started"], row["finished"], row["accepted_end"],
                              row["refused_end"], row["service_p99_ns"]), (3, 2, 1, 1, 10000))
            with self.assertRaises(ValueError):
                check(path, "normal", 12287, 10000, 3)
            with self.assertRaises(AssertionError):
                check(path, "normal", 4095, 10000, 4)


if __name__ == "__main__":
    unittest.main()
