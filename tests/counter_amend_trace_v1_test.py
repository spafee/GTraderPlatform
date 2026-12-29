"""Verify that confirmation diagnostics use one real sample and never gate performance."""
import subprocess
import sys
from pathlib import Path


def check(output, traced, full=False):
    rows = [dict(token.split("=", 1) for token in line.split() if "=" in token)
            for line in output.splitlines()]
    n = 40000 if full else 32
    stages = {row["stage"]: row for row in rows if row.get("vendor") == "FIX" and "stage" in row}
    for stage in stages.values():
        assert int(stage["p99_ns"]) <= int(stage["p999_ns"]) <= int(stage["p9999_ns"]) <= int(stage["max_ns"])
    summary, = [r for r in rows if "fix_confirmation_samples" in r]
    assert summary["traced"] == str(int(traced))
    assert summary["fix_confirmation_samples"] == stages["DE"]["n"] == stages["AE"]["n"] == str(n)
    phases = [r for r in rows if "confirmation_phase_route" in r]
    routes = [r for r in rows if r.get("stage") == "DE"]
    assert len(phases) == len(routes) and (len(routes) == 5 if full else len(routes) in (4, 5))
    for k, (phase, route) in enumerate(zip(phases, routes)):
        assert phase["confirmation_phase_route"] == route["counter_route"] == str(k)
        assert phase["n"] == route["n"] == str(n)
        assert phase["max_ns"] == route["max_ns"]
        assert 0 < int(phase["seq"]) <= n and 0 <= int(phase["d_phase_ns"]) < 1000000
        slow, cross, both = (int(phase[key]) for key in ("over_10us", "cross_ms", "slow_cross_ms"))
        assert max(0, slow + cross - n) <= both <= min(slow, cross) <= n
        assert (slow > 0) == (int(phase["max_ns"]) > 10000)
    fix = phases[int(stages["DE"]["counter_route"])]
    for key in ("cross_ms", "over_10us", "slow_cross_ms"):
        assert summary[key] == fix[key]
    peak, = [r for r in rows if "fix_end_to_end_peak" in r]
    assert peak["ae_ns"] == stages["AE"]["max_ns"]
    assert 0 <= int(peak["d_phase_ns"]) < 1000000
    assert int(peak["ae_ns"]) == sum(int(peak[key]) for key in ("ab_ns", "bc_ns", "cd_ns", "de_ns"))
    top = [r for r in rows if "fix_confirmation_rank" in r]
    assert len(top) == len({r["seq"] for r in top}) == (10 if traced else 1)
    assert top[0]["de_ns"] == stages["DE"]["max_ns"]
    assert top[0]["seq"] == fix["seq"] and top[0]["d_phase_ns"] == fix["d_phase_ns"]
    assert top[n - 1 - n * 9999 // 10000]["de_ns"] == stages["DE"]["p9999_ns"]
    slow = int(summary["over_10us"])
    late = [r for r in top if int(r["de_ns"]) > 10000]
    assert len(late) == min(slow, len(top))
    shown = sum(int(r["cross_ms"]) for r in late)
    assert shown <= int(summary["slow_cross_ms"]) <= shown + slow - len(late)
    if traced and sys.platform.startswith("linux"):
        for kind, keys in (("switch", ("voluntary", "involuntary")), ("fault", ("minor", "major"))):
            observed = sum(any(int(r[key]) for key in keys) for r in late)
            count = int(summary["slow_" + kind])
            assert observed <= count <= observed + slow - len(late)
            assert count <= int(summary["with_" + kind]) <= count + n - slow
    for i, row in enumerate(top):
        assert int(row["fix_confirmation_rank"]) == i + 1
        assert 0 < int(row["seq"]) <= n
        assert not i or int(row["de_ns"]) <= int(top[i - 1]["de_ns"])
        assert int(row["ae_ns"]) >= int(row["de_ns"])
        assert 0 <= int(row["d_phase_ns"]) < 1000000
        assert int(row["cross_ms"]) == (int(row["d_phase_ns"]) + int(row["de_ns"]) >= 1000000)
        if row["seq"] == peak["fix_end_to_end_peak"]:
            for key in ("de_ns", "ae_ns", "d_phase_ns"):
                assert row[key] == peak[key]
        for key in ("check_ns", "frame_ns", "apply_ns", "decode_ns", "locate_ns", "commit_ns"):
            assert (key in row) == traced
            if traced:
                assert int(row[key]) >= 0
        if traced:
            assert int(row["de_ns"]) == sum(int(row[key]) for key in ("check_ns", "frame_ns", "apply_ns"))
            assert int(row["apply_ns"]) == sum(int(row[key]) for key in ("decode_ns", "locate_ns", "commit_ns"))
        if sys.platform.startswith("linux"):
            for key in ("cpu_enclosing_ns", "voluntary", "involuntary", "minor", "major"):
                assert (key in row) == traced
                if traced:
                    assert int(row[key]) >= 0


if sys.argv[1] == "--full":
    check(Path(sys.argv[2]).read_text(), True, True)
    sys.exit(0)

for mode in ("--amend", "--amend-trace"):
    result = subprocess.run([sys.argv[1], mode], check=True, text=True, capture_output=True)
    check(result.stdout, mode == "--amend-trace")
denied = subprocess.run([sys.argv[1], "--amend-trace", "--application-capacity"],
                        capture_output=True, text=True)
assert denied.returncode and "diagnostic only" in denied.stderr
