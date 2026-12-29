"""Verify that confirmation diagnostics use one real sample and never gate performance."""
import subprocess
import sys


def run(mode):
    result = subprocess.run([sys.argv[1], mode], check=True, text=True, capture_output=True)
    rows = [dict(token.split("=", 1) for token in line.split() if "=" in token)
            for line in result.stdout.splitlines()]
    traced = mode == "--amend-trace"
    stages = {row["stage"]: row for row in rows if row.get("vendor") == "FIX" and "stage" in row}
    for stage in stages.values():
        assert int(stage["p99_ns"]) <= int(stage["p999_ns"]) <= int(stage["p9999_ns"]) <= int(stage["max_ns"])
    summary, = [r for r in rows if "fix_confirmation_samples" in r]
    assert summary["traced"] == str(int(traced))
    assert summary["fix_confirmation_samples"] == stages["DE"]["n"] == "32"
    peak, = [r for r in rows if "fix_end_to_end_peak" in r]
    assert peak["ae_ns"] == stages["AE"]["max_ns"]
    assert int(peak["ae_ns"]) == sum(int(peak[key]) for key in ("ab_ns", "bc_ns", "cd_ns", "de_ns"))
    top = [r for r in rows if "fix_confirmation_rank" in r]
    assert len(top) == len({r["seq"] for r in top}) == (10 if traced else 1)
    assert top[0]["de_ns"] == stages["DE"]["max_ns"]
    for i, row in enumerate(top):
        assert int(row["fix_confirmation_rank"]) == i + 1
        assert 0 < int(row["seq"]) <= 32
        assert not i or int(row["de_ns"]) <= int(top[i - 1]["de_ns"])
        assert int(row["ae_ns"]) >= int(row["de_ns"])
        assert ("apply_ns" in row) == traced
        if traced:
            assert int(row["de_ns"]) == sum(int(row[key]) for key in ("check_ns", "frame_ns", "apply_ns"))
        if sys.platform.startswith("linux"):
            for key in ("cpu_enclosing_ns", "voluntary", "involuntary", "minor", "major"):
                assert (key in row) == traced
                if traced:
                    assert int(row[key]) >= 0


run("--amend")
run("--amend-trace")
denied = subprocess.run([sys.argv[1], "--amend-trace", "--application-capacity"],
                        capture_output=True, text=True)
assert denied.returncode and "diagnostic only" in denied.stderr
