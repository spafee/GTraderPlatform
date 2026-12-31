"""The supervisor must suppress all but the probe's typed status messages."""
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def check(stage, code, ok, probe="ctp", arguments=()):
    with tempfile.TemporaryDirectory() as temp:
        stub = Path(temp) / "local stub"
        stub.write_text("#!/bin/sh\nread -r line\necho \"$line\"\necho \"$line\" >&2\n"
                        "echo '" + stage + "' >&3\nexit " + str(code) + "\n")
        stub.chmod(0o700)
        p = subprocess.run([sys.executable, HERE / "run.py", "--simulation", probe, stub, *arguments],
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


def market_status(prefix, **counts):
    return "\n".join(f"{prefix}={key} code=0 rows={count}" for key, count in counts.items())


ctp_market = market_status("ctp_md", connect=1, identity_absent=1, login=1, subscriptions=2, pushes=5,
                           accepted=4, rejected=1, first_valid=2, second_valid=2,
                           time=0, empty_book=1, price=0, quantity=0, spread=0, off_grid=0, cleared=2, passed=0)
check(ctp_market, 0, True, "ctp_market", ("--bound-md",))
check(ctp_market, 0, False, "ctp_market")
check(ctp_market.replace("empty_book code=0 rows=1", "empty_book code=0 rows=0"), 0, False, "ctp_market", ("--bound-md",))
check(ctp_market.replace("pushes code=0 rows=5", "pushes code=0 rows=6"), 0, False, "ctp_market", ("--bound-md",))
tap_market = market_status("tap_quote", login=1, day_known=0, cleared=1, subscriptions=1, valid_snapshots=1,
                           empty_snapshot=0, pushes=3, accepted=2, state_missing=2, rejected=1, time=0,
                           empty_book=1, price=0, quantity=0, spread=0, off_grid=0, passed=0)
symbols = ("NYMEX", "CL", "2702")
check(tap_market, 0, True, "tap_market", symbols)
check(tap_market.replace("empty_book code=0 rows=1", "empty_book code=0 rows=0"), 0, False, "tap_market", symbols)
check(tap_market.replace("valid_snapshots code=0 rows=1", "valid_snapshots code=0 rows=0"), 0, False, "tap_market", symbols)
check(tap_market, 1, False, "tap_market", symbols)
check(tap_market.replace("state_missing", "fixture_private_value"), 0, False, "tap_market", symbols)
print("supervisor output checks passed")
