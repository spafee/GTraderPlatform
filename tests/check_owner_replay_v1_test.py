"""Regression tests for missing and skipped replay gates using real CTest."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

CHECK = Path(__file__).resolve().parents[1] / "tools/check_owner_replay_v1.py"


class Gate(unittest.TestCase):
    def test_ctest_result(self):
        run = f'add_test(memory_owner_replay_v1 "{sys.executable}" "-c" "pass")\n'
        properties = 'set_tests_properties(memory_owner_replay_v1 PROPERTIES '
        with tempfile.TemporaryDirectory() as directory:
            for case in (run, "", run.replace("_v1", "_v1_other"),
                         run + properties + "DISABLED ON)",
                         run + properties + "SKIP_RETURN_CODE 0)",
                         run.replace("pass", "raise SystemExit(1)")):
                with self.subTest(case=case):
                    (Path(directory) / "CTestTestfile.cmake").write_text(case + "\n")
                    result = subprocess.run([sys.executable, CHECK, directory],
                                            capture_output=True, text=True)
                    self.assertEqual(result.returncode == 0, case == run,
                                     result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
