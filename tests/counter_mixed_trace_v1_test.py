"""Mixed FIX tail diagnostics must use complete, same-order samples."""
from pathlib import Path
import subprocess
import sys


def archive_io(output, joint):
    def record(prefix):
        line, = (s for s in output.splitlines() if s.startswith(prefix))
        return dict(field.split("=", 1) for field in line.split())

    stats = {k: int(v) for k, v in record("native_batches=").items()}
    rows = record("native_verified=")
    assert stats["synced_rows"] == int(rows["native_verified"])
    assert stats["write_bytes"] == int(record("retained_native_bytes=")["retained_native_bytes"])
    assert stats["write_calls"] >= stats["native_batches"] == stats["sync_calls"] > 0
    assert 1 <= stats["batch_max_rows"] <= 512
    assert stats["native_batches"] <= stats["synced_rows"] <= stats["native_batches"] * stats["batch_max_rows"]
    assert (stats["injected_ns"] > 0) == joint
    for stage in ("write", "sync"):
        assert 0 <= stats[stage + "_max_ns"] <= stats[stage + "_total_ns"]
        assert 1 <= stats[stage + "_max_end"] <= stats["synced_rows"]
    assert 0 <= int(rows["native_peak_queued"]) <= int(rows["native_peak_gap"])
    windows = [dict(field.split("=", 1) for field in line.split())
               for line in output.splitlines() if line.startswith("native_window=")]
    assert [r["native_window"] for r in windows] == ["write", "sync", "queue"]
    for row in windows:
        kind = row.pop("native_window")
        w = {k: int(v) for k, v in row.items()}
        if kind == "queue":
            assert w["queued"] == int(rows["native_peak_queued"])
            if w["queued"]:
                assert w["queued"] <= w["cut"] - w["confirmed"] <= int(rows["native_peak_gap"])
                if w["covered"]:
                    assert w["covered"] > w["index"] and w["through"] >= w["cut"]
                    delta = w["cover_b_ns"] - w["b_ns"]
                    assert delta > 0 and w["rows_per_s"] == (w["through"] - w["confirmed"]) * 10**9 // delta
        else:
            assert w["through"] == stats[kind + "_max_end"]
            assert w["end_ns"] - w["start_ns"] >= stats[kind + "_max_ns"]
            if w["overlaps"]:
                assert max(w["start_ns"], w["b_ns"]) < min(w["end_ns"], w["c_ns"])
        assert ("index" in w) == bool(w.get("queued", w.get("overlaps")))
        if "index" in w:
            assert w["a_ns"] <= w["b_ns"] <= w["c_ns"] <= w["d_ns"] and w["order"] > 0
            assert w["bc_ns"] == w["c_ns"] - w["b_ns"] and w["ad_ns"] == w["d_ns"] - w["a_ns"]


def check(output, traced, full=False, burst=False):
    archive_io(output, burst or "joint_recovery_orders=" in output)
    rows = [dict(field.split("=", 1) for field in line.split())
            for line in output.splitlines() if line.startswith("fix_mixed_")]
    summary, = [r for r in rows if "fix_mixed_samples" in r]
    assert int(summary["traced"]) == traced
    n = 32768 if burst else 40000 if full else 160
    assert int(summary["fix_mixed_samples"]) == n
    assert int(summary["warm"]) + int(summary["ready"]) == n
    slow = int(summary["over_10us"])
    assert 0 <= int(summary["over_100us"]) <= slow <= n
    assert 0 <= int(summary["slow_warm"]) <= min(slow, int(summary["warm"]))
    assert 0 <= slow - int(summary["slow_warm"]) <= int(summary["ready"])
    if traced and sys.platform.startswith("linux"):
        for kind in ("fault", "switch"):
            assert 0 <= int(summary["slow_" + kind]) <= min(slow, int(summary["with_" + kind]))
            assert 0 <= int(summary["spike_" + kind]) <= min(int(summary["over_100us"]),
                                                              int(summary["slow_" + kind]))
    ranks = [r for r in rows if "fix_mixed_rank" in r]
    assert len(ranks) == len({r["index"] for r in ranks}) == 10
    assert ranks[0]["bc_ns"] == summary["max_ns"]
    assert ranks[n - 1 - n * 9999 // 10000]["bc_ns"] == summary["p9999_ns"]
    if burst:
        # Even a zero-interval producer may be descheduled before publishing.
        assert "mixed_active_sampled=1280" in output
        assert "mixed_protocols=5 orders=163840 slots=1300 segments=64 confirmed=63 retained=1" in output
        assert "native_replay=matched" in output and "joint_recovery_orders=163840 full_state=matched" in output
        assert "post_recovery_orders=192 fresh_routes=3 held_lots=8 duplicate_fills=128 state=matched" in output
        assert "enforce_performance=1" not in output
    elif full:
        binding, = [dict(field.split("=", 1) for field in line.split())
                    for line in output.splitlines() if line.startswith("binding_tail=2 stage=BC ")]
        for key in ("p99_ns", "p999_ns", "p9999_ns", "max_ns"):
            assert summary[key] == binding[key], key
        assert summary["over_10us"] == binding["over_budget"]
        peak, = [dict(field.split("=", 1) for field in line.split())
                 for line in output.splitlines() if line.startswith("binding_bc_peak=2 ")]
        for key in ("index", "ab_ns", "bc_ns", "cd_ns", "ad_ns", "b_phase_ns"):
            assert peak[key] == ranks[0][key], key
        assert "native_replay=matched" in output
        assert "mixed_protocols=5 orders=200000 slots=500000 segments=10 confirmed=9 retained=1" in output
        assert f"enforce_performance={int(not traced)}" in output
    else:
        assert ranks[0]["bc_ns"] == summary["p999_ns"]
        assert ranks[1]["bc_ns"] == summary["p99_ns"]
    assert ranks == sorted(ranks, key=lambda r: (-int(r["bc_ns"]), int(r["index"])))
    for i, row in enumerate(ranks):
        assert int(row["fix_mixed_rank"]) == i + 1
        index, route, routes = (int(row[k]) for k in ("index", "route", "routes"))
        assert 0 <= index < n * routes and route == 2 and (routes == 5 if full or burst else routes in (4, 5))
        assert index % routes == route and index // routes == int(row["seq"]) - 1
        assert int(row["segment"]) == index // (n // (64 if burst else 10) * routes) + 1
        assert int(row["b_phase_10ms_ns"]) % 1000000 == int(row["b_phase_ns"])
        assert 0 <= int(row["b_phase_10ms_ns"]) < 10000000
        assert int(row["ad_ns"]) == sum(int(row[k]) for k in ("ab_ns", "bc_ns", "cd_ns"))
        assert int(row["cross_ms"]) == (int(row["b_phase_ns"]) + int(row["bc_ns"]) >= 1000000)
        assert ("reserve_ns" in row) == traced
        if traced:
            assert int(row["bc_ns"]) == sum(int(row[k]) for k in ("frame_ns", "reserve_ns", "submit_ns"))
        if sys.platform.startswith("linux"):
            for key in ("cpu_enclosing_ns", "voluntary", "involuntary", "minor", "major"):
                assert (key in row) == traced
                if traced:
                    assert int(row[key]) >= 0


if sys.argv[1] == "--burst":
    for name, traced, requested in (("long-results", False, 1), ("shared", True, 0), ("isolated", True, 1)):
        output = (Path(sys.argv[2]) / name).read_text()
        check(output, traced, burst=True)
        placement, = [dict(x.split("=", 1) for x in line.split()) for line in output.splitlines()
                      if line.startswith("burst_placement=")]
        assert int(placement["burst_placement"]) == requested
        assert 0 <= int(placement["applied"]) <= requested
        assert (placement["applied"] == "1") == (" placement=1 " in output)
    sys.exit(0)

if sys.argv[1] == "--full":
    for log in ("mixed-1", "mixed-2", "mixed-results", "joint-results", "fix-mixed-trace"):
        check((Path(sys.argv[2]) / log).read_text(), log == "fix-mixed-trace", True)
    sys.exit(0)

for mode in ("--mixed", "--mixed-trace"):
    result = subprocess.run([sys.argv[1], mode], check=True, text=True, capture_output=True)
    check(result.stdout, mode == "--mixed-trace")

denied = subprocess.run([sys.argv[1], "--mixed-trace", "--application-capacity"],
                        capture_output=True, text=True)
assert denied.returncode and "diagnostic only" in denied.stderr

for args in (["--joint-retention-trace", "--application-capacity"],
             ["--joint-retention", "--inherit-cpus"], ["--mixed", "--inherit-cpus"]):
    result = subprocess.run([sys.argv[1], *args], capture_output=True, text=True)
    assert result.returncode and "usage:" in result.stderr
