"""Run one explicitly selected simulator check using a private input pipe."""
from pathlib import Path
import os
import re
import resource
import subprocess
import sys
import tempfile

SEQUENCES = {
    b"ctp_trade": (b"connect auth login funds positions passed",),
    b"ctp_md": (b"connect login passed", b"connect implicit_login_id login passed"),
    b"tap_trade": (b"connected login ready accounts funds positions passed",
                   b"login ready accounts funds positions passed"),
    b"tap_quote": (b"login ready commodities passed",),
}
ERRORS = {
    b"ctp_trade": {b"create"},
    b"ctp_md": {b"create"},
    b"tap_trade": set(b"""input create host login_request notify ready_timeout disconnected
        invalid_reply session_mismatch unexpected_ready login_mismatch account_mismatch
        invalid_account no_account no_funds ambiguous_account reconnect duplicate_login
        second_auth_required user_not_authorized""".split()),
    b"tap_quote": set(b"""input create host login_request notify ready_timeout disconnected
        invalid_reply session_mismatch unexpected_ready login_mismatch log_level log_path
        no_commodities query_request query_timeout""".split()),
}


def run(name, executable):
    # Standard streams can contain vendor diagnostics. Only fd 3 is for
    # structural progress records. Never forward raw messages on failure.
    if sys.stdin.isatty():
        return 2
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    binary = Path(executable).resolve(strict=True)
    with tempfile.TemporaryDirectory() as directory:
        proc = subprocess.run(
            ["/bin/sh", "-c", 'exec "$1" 3>&1 >/dev/null 2>&1', "sh", binary],
            cwd=directory, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            timeout=90 if name == "ctp" else 60,
        )
    pattern = rb"(ctp_md|ctp_trade|tap_trade|tap_quote)=([a-z_]{1,48}) code=(-?\d{1,10}) rows=(\d{1,10})"
    lines = proc.stdout.splitlines()
    if not lines:
        return 1
    expected = {b"ctp_trade", b"ctp_md"} if name == "ctp" else {name.encode()}
    stages = []
    for line in lines:
        match = re.fullmatch(pattern, line)
        if not match or match[1] not in expected:
            return 1
        expected = {match[1]}
        sequence = SEQUENCES[match[1]]
        if match[2] not in ERRORS[match[1]] and not any(match[2] in s.split() for s in sequence):
            return 1
        if not proc.returncode and match[3] != b"0":
            return 1
        if not proc.returncode and match[2] == b"commodities" and not int(match[4]):
            return 1
        stages.append(match[2])
    if proc.returncode and b"passed" in stages:
        return 1
    if not proc.returncode and (b" ".join(stages) not in sequence or
                               not lines[-1].endswith(b"=passed code=0 rows=0")):
        return 1
    for line in lines:
        print(line.decode("ascii"))
    return int(bool(proc.returncode))


if __name__ == "__main__":
    if len(sys.argv) != 4 or sys.argv[1] != "--simulation" or sys.argv[2] not in ("ctp", "tap_trade", "tap_quote"):
        sys.exit("usage: run.py --simulation {ctp|tap_trade|tap_quote} PROBE_PATH")
    try:
        sys.exit(run(sys.argv[2], sys.argv[3]))
    except (OSError, subprocess.TimeoutExpired, ValueError):
        sys.exit("simulation probe unavailable or timed out")
