"""Offline, continuous quote publication through repeated three-slot retirements."""
from datetime import date, timedelta
from pathlib import Path
import os
import subprocess
import sys
import tempfile


def fields(line, prefix):
    tag, *items = line.split()
    assert tag == prefix, line
    return {k: int(v) for k, v in (item.split("=") for item in items)}


def command(root, days, **updates):
    config = root.with_suffix(".cfg")
    values = dict(accounts=2, strategies=2, contracts=2, rounds=4, segments=2,
                  slots=3, interval_us=250, day=20241128, next_day=20241129,
                  depth=2, mixed=1, daily=1, budget_mib=512)
    values.update(updates)
    config.write_text("".join(f"{k}={v}\n" for k, v in values.items()))
    return [sys.argv[1], "--daily-rolling", str(root), str(config), str(days)]


def rolling(root, capacity):
    days = 50
    rounds, lots = (250, 1) if capacity else (4, 2)
    options = dict(rounds=rounds, depth=32, mixed=0, budget_mib=8192,
                   order_slots=500000) if capacity else {}
    cmd = command(root, days, **options)
    output = subprocess.check_output(cmd, text=True, timeout=480).splitlines()
    if output[0].startswith("allowed_cpus="):
        print(output.pop(0), flush=True)
    assert len(output) == days + 1
    current, balance = date(2024, 11, 28), 10**15
    opened = 2 * 2 * rounds * lots
    for i, line in enumerate(output[:-1]):
        result = fields(line, "rolling_day")
        pnl = 0
        for k in range(2):
            mark = 98 + (i + k) % 3
            prior = 98 + (i - 1 + k) % 3
            pnl += 100 * opened * (mark - 99 + i * (mark - prior))
        fee = 3 * opened
        balance += pnl - fee
        assert result == dict(day=int(current.strftime("%Y%m%d")), fees=2 * fee,
                              mtm=2 * pnl, receipts=2, balance_first=balance), result
        current += timedelta(days=3 if current.weekday() == 4 else 1)
    print(output[-1], flush=True)
    result = fields(output[-1], "rolling_completed")
    assert result["days"] == days and result["segments"] == result["receipts"] == 100
    assert result["slots"] == result["peak_live"] == 3 and result["active_tail"] == 1
    assert result["lookups"] == 300 and result["recovered"] == 1
    assert result["settled"] == 8 * rounds * 100 and result["orders"] == 8 * rounds * 101
    assert result["recovery_ns"] > 0 and result["peak_rss_bytes"] and result["files_bytes"]
    assert result["samples"] == result["orders"] and result["active_samples"] <= result["orders"]
    assert result["prepare_max_ns"] >= result["prepare_p99_ns"] > 0
    assert result["rotations"] == 100 and result["rotation_max_ns"] >= result["rotation_p99_ns"] > 0
    assert result["refused"] == result["frozen"] == 0
    assert 0 < result["BC_p99_ns"] <= result["AC_p99_ns"] <= result["AD_p99_ns"]
    assert result["max_queue_ns"] > 0 and 0 <= result["backlog_peak"] < result["orders"]
    assert sum(1 for _ in (root / "segments").glob("*/committed")) == 100
    assert (root / "new").stat().st_size > 0
    if capacity:
        assert result["active_samples"]
        if os.environ.get("GTRADER_ENFORCE_PERFORMANCE") == "1":
            assert result["peak"] >= 4000
            assert result["BC_p99_ns"] <= 10000
            assert result["AC_p99_ns"] <= 50000
            assert result["AD_p99_ns"] <= 100000
        assert 0 < result["active_BC_p99_ns"] <= result["active_AC_p99_ns"] <= result["active_AD_p99_ns"]


def missing(root, target):
    # The first settlement has been published before the day line appears.
    # Leave the producer running while removing one previously confirmed input.
    cmd = command(root, 5, interval_us=2000)
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as child:
        assert fields(child.stdout.readline(), "rolling_day")["day"] == 20241128
        path = root / target
        path.rename(root / "detached")
        out, err = child.communicate(timeout=60)
    assert child.returncode == 1 and "frozen=1" in err, (out, err)
    assert "rolling_completed" not in out and not path.exists() and not (root / "new").exists()
    # Detect the loss during the active run, before taking the terminal
    # restart snapshot. A failure only when reopening history is too late.
    stopped = next(line for line in err.splitlines() if line.startswith("rolling_stopped "))
    assert fields(stopped, "rolling_stopped")["completed"] < 11 * 32, (out, err)
    assert out.count("rolling_day ") < 4 and not (root / "manifest").exists(), (out, err)
    assert len(list((root / "segments" / "1").glob("settlement-v1-*"))) == 1


with tempfile.TemporaryDirectory() as folder:
    base = Path(folder)
    assert sys.argv[2:] in ([], ["--capacity"], ["capacity"])
    capacity = bool(sys.argv[2:])
    rolling(base / "long", capacity)
    if not capacity:
        missing(base / "receipt", "segments/1/committed")
        missing(base / "proof", "segments.control/2.proof")
        for name, days, options in [("slots", 5, {"slots": 2}), ("days", 0, {}),
                                    ("disk", 5, {"min_disk": 2**63})]:
            run = subprocess.run(command(base / name, days, **options), capture_output=True,
                                 text=True, timeout=30)
            assert run.returncode == 1 and not (base / name / "primary").exists(), run
