"""The supervisor must suppress all but the probe's typed status messages."""
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def check(stage, code, ok, probe="ctp"):
    with tempfile.TemporaryDirectory() as temp:
        stub = Path(temp) / "local stub"
        stub.write_text("#!/bin/sh\nread -r line\necho \"$line\"\necho \"$line\" >&2\n"
                        "echo '" + stage + "' >&3\nexit " + str(code) + "\n")
        stub.chmod(0o700)
        p = subprocess.run([sys.executable, HERE / "run.py", "--simulation", probe, stub],
                           capture_output=True, text=True, input="fixture_private_value\n", timeout=5)
        if (p.returncode == 0) != ok or p.stderr or "fixture_private_value" in p.stdout:
            raise AssertionError("supervisor failure")
        if ok and p.stdout != stage + "\n":
            raise AssertionError("missing typed result")
        if not ok and "passed" in p.stdout:
            raise AssertionError("unexpected success line")


passed = "".join("ctp_trade=" + s + " code=0 rows=1\n" for s in "connect auth login funds positions".split())
passed += "ctp_trade=passed code=0 rows=0"
check(passed, 0, True)
check(passed, 1, False)
check(passed + "\n" + passed, 0, False)
check("ctp_trade=connect code=0 rows=1", 0, False)
check("tap_trade=passed code=0 rows=0", 0, False)
check("ctp_md=login code=0 rows=1\n" + passed, 0, False)
check("fixture_private_value\n" + passed, 0, False)
check(passed.replace("auth code=0", "auth code=9"), 0, False)
check("ctp_trade=passed code=0 rows=0", 0, False)
check("ctp_trade=fixture_private_value code=0 rows=0", 1, False)
quote = ("tap_quote=login code=0 rows=0\ntap_quote=ready code=0 rows=0\n"
         "tap_quote=commodities code=0 rows=2\ntap_quote=passed code=0 rows=0")
check(quote, 0, True, "tap_quote")
check(quote.replace("rows=2", "rows=0"), 0, False, "tap_quote")
print("supervisor output checks passed")
