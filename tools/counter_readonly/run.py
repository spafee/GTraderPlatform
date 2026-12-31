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


MARKET = {
    "ctp_market": (b"ctp_md", b"connect login subscriptions pushes accepted rejected first_valid second_valid "
                   b"time empty_book price quantity spread off_grid cleared passed"),
    "tap_market": (b"tap_quote", b"login day_known cleared subscriptions valid_snapshots empty_snapshot "
                   b"pushes accepted state_missing rejected time empty_book price quantity spread off_grid passed"),
}
MARKET_ERRORS = set(b"""input create notify host login_request login_error login_identity login_reply login_day
    login_timeout connect_timeout disconnected connect error logged_out unsubscribed login_send ready_order
    reconnect subscribe_send subscribe_error subscribe_reply bind unexpected_quote stale_quote quote_identity
    readback quote_timeout unsubscribe stale_close log_level log_path ready_timeout request request_timeout
    session_mismatch not_found response reply_order missing_product duplicate_product invalid_tick
    missing_contract ambiguous_contract subscription_reply invalid_snapshot""".split())


def market_status(name, arguments, lines, rc):
    prefix, sequence = MARKET[name]
    expected = sequence.split()
    values = {}
    for line in lines:
        m = re.fullmatch(prefix + rb"=([a-z_]{1,48}) code=(-?\d{1,10}) rows=(\d{1,10})", line)
        if not m or m[1] in values:
            return False
        if m[1] == b"identity_absent" and name == "ctp_market" and arguments == ["--bound-md"]:
            expected.insert(1, m[1])
        if m[1] not in expected and not (rc and m[1] in MARKET_ERRORS):
            return False
        if not rc and m[2] != b"0":
            return False
        values[m[1]] = int(m[3])
    if rc:
        return b"passed" not in values
    if list(values) != expected or values[b"passed"] or values[b"login"] != 1:
        return False
    if values[b"accepted"] + values[b"rejected"] != values[b"pushes"]:
        return False
    reasons = b"time empty_book price quantity spread off_grid".split()
    if sum(values[k] for k in reasons) != values[b"rejected"]:
        return False
    if name == "ctp_market":
        return (values[b"connect"] == values.get(b"identity_absent", 1) == 1
                and values[b"subscriptions"] == values[b"cleared"] == 2
                and min(values[b"first_valid"], values[b"second_valid"]) >= 2
                and values[b"first_valid"] + values[b"second_valid"] == values[b"accepted"])
    return (values[b"subscriptions"] == values[b"cleared"] == 1
            and values[b"valid_snapshots"] + values[b"empty_snapshot"] == 1
            and values[b"accepted"] >= 2 and values[b"day_known"] <= 1
            and values[b"state_missing"] <= values[b"accepted"])


def run(name, executable, arguments):
    # Standard streams can contain vendor diagnostics. Only fd 3 is for
    # structural progress records. Never forward raw messages on failure.
    if sys.stdin.isatty():
        return 2
    if name == "ctp_market":
        if arguments not in ([], ["--bound-md"]):
            return 2
    elif name == "tap_market":
        if len(arguments) != 3 or not all(re.fullmatch(r"[A-Z0-9]{1,10}", v) for v in arguments):
            return 2
    elif arguments:
        return 2
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    binary = Path(executable).resolve(strict=True)
    extra = ["--simulation", *arguments] if name in MARKET else []
    with tempfile.TemporaryDirectory() as directory:
        proc = subprocess.run(
            ["/bin/sh", "-c", 'exec "$@" 3>&1 >/dev/null 2>&1', "sh", binary, *extra],
            cwd=directory, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            timeout={"ctp": 90, "ctp_market": 190}.get(name, 60),
        )
    pattern = rb"(ctp_md|ctp_trade|tap_trade|tap_quote)=([a-z_]{1,48}) code=(-?\d{1,10}) rows=(\d{1,10})"
    lines = proc.stdout.splitlines()
    if not lines:
        return 1
    if name in MARKET:
        if not market_status(name, arguments, lines, proc.returncode):
            return 1
        for line in lines:
            print(line.decode("ascii"))
        return int(bool(proc.returncode))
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
    if len(sys.argv) < 4 or sys.argv[1] != "--simulation" or sys.argv[2] not in ("ctp", "tap_trade", "tap_quote", *MARKET):
        sys.exit("usage: run.py --simulation PROBE_NAME PROBE_PATH [MARKET_ARGS...]")
    try:
        sys.exit(run(sys.argv[2], sys.argv[3], sys.argv[4:]))
    except (OSError, subprocess.TimeoutExpired, ValueError):
        sys.exit("simulation probe unavailable or timed out")
