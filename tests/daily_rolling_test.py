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


def command(root, days, *, test="fixture", **updates):
    config = root.with_suffix(".cfg")
    values = dict(accounts=2, strategies=2, contracts=2, rounds=4, segments=2,
                  slots=3, interval_us=250, day=20241128, next_day=20241129,
                  depth=2, mixed=1, daily=1, budget_mib=512)
    values.update(updates)
    config.write_text("".join(f"{k}={v}\n" for k, v in values.items()))
    args = [str(root), str(config), str(days)]
    if test:
        return [sys.argv[1], "--test-daily-rolling", *args, test]
    return [sys.argv[1], "--daily-rolling", *args]


def diagnostics(lines, routes, orders):
    def counts(raw, bins, samples):
        pairs = [tuple(map(int, pair.split("/"))) for pair in raw.split(",")]
        assert len(pairs) == bins and all(0 <= slow <= n for slow, n in pairs), pairs
        assert sum(n for _, n in pairs) == samples, pairs
        return sum(slow for slow, _ in pairs)

    assert len(lines) == 5 * routes + 1 and orders % routes == 0, lines
    total_slow, n = 0, orders // routes
    stages = [("AB", 50000), ("BC", 10000), ("AC", 50000), ("AD", 100000)]
    for k in range(routes):
        label, phases = lines[5 * k].split(" over_total=")
        assert label == f"binding_core_phase={k}"
        slow = counts(phases, 4, n)
        for i, (stage, budget) in enumerate(stages, 1):
            label, row = lines[5 * k + i].split(" ", 1)
            assert label == f"binding_tail={k}", label
            tail = fields(row, f"stage={stage}")
            assert tail["n"] == n and tail["budget_ns"] == budget
            assert 0 <= tail["p99_ns"] <= tail["p999_ns"] <= tail["p9999_ns"] <= tail["max_ns"]
            assert 0 <= tail["over_budget"] <= n
            if stage == "BC":
                assert slow == tail["over_budget"]
                total_slow += slow
    label, phases = lines[-1].split("=")
    assert label == "application_core_over_10us_by_phase_50us"
    assert counts(phases, 20, orders) == total_slow


def timeline(stderr, terms, count, interval, complete=True):
    samples = [fields(line, "rolling_timing") for line in stderr.splitlines()
               if line.startswith("rolling_timing ")]
    assert len(samples) == terms
    for term, sample in enumerate(samples, 1):
        assert sample["term"] == term
        assert sample["published"] == sample["confirmed"] + sample["gap"]
        assert sample["in_flight"] >= 0 and sample["queued"] >= 0
        assert sample["gap"] == sample["in_flight"] + sample["queued"]
        assert sample["published"] > 0 and sample["pending"] >= 0
        assert sample["due_ns"] == (term - 1) * count * interval * 1000
        assert sample["due_ns"] <= sample["first_a_ns"] <= sample["first_b_ns"] <= sample["last_d_ns"]
        assert 0 <= sample["slow_bc"] <= count
        if term > 1:
            assert samples[term-2]["last_d_ns"] <= sample["entered_ns"] <= sample["first_b_ns"]
        if complete and term < terms:
            assert sample["prepared_ns"] > 0
        # Only the even member owns the pair's cold join observations.
        waits = 0
        for side in ("first", "second"):
            prefix = side + "_primary_"
            published, confirmed, writing, queued, verified, wait = (
                sample[prefix + key] for key in
                ("published", "confirmed", "in_flight", "queued", "verified", "join_ns"))
            assert min(confirmed, writing, queued, verified, wait) >= 0
            assert published == confirmed + writing + queued
            assert verified <= published
            if term % 2:
                assert published == verified == wait == 0
            elif complete:
                assert verified == published > 0
            early, recheck = sample[prefix + "early_seal"], sample[prefix + "recheck_ns"]
            assert early in (0, 1) and recheck >= 0
            if early:
                assert verified == confirmed == published > 0 and term % 2 == 0
            else:
                assert recheck == 0
            assert sample[prefix + "join_phase"] in range(5)
            for call in ("write_ns", "sync_ns"):
                assert 0 <= sample[prefix + "longest_" + call] <= sample[prefix + call]
            if verified:
                assert sample[prefix + "bytes"] > 0 and sample[prefix + "sync_calls"] > 0
                assert sample[prefix + "readback_ns"] >= 0
            if term % 2:
                assert all(v == 0 for k, v in sample.items() if k.startswith(prefix))
            waits += wait + recheck
        replica_wait = 0
        for side in ("first", "second"):
            prefix = side + "_replica_"
            attempt, published, confirmed, writing, queued, final, wait = (
                sample[prefix + key] for key in
                ("attempt", "published", "confirmed", "in_flight", "queued", "final", "join_ns"))
            assert published == confirmed + writing + queued
            assert 0 <= confirmed <= final <= published
            if not attempt:
                assert published == wait == 0
            else:
                assert term % 2 == 0 and published == sample[side + "_primary_published"]
            replica_wait += wait
        assert replica_wait <= sample["cleanup_release_ns"]
        if term % 2:
            assert sample["directory_ns"] == 0
        elif complete:
            assert 0 < sample["directory_ns"] <= sample["prepared_ns"]
        if complete and term % 2 == 0:
            phases = [sample["cleanup_" + name + "_ns"] for name in
                      ("dispatch", "seal", "release", "notice", "collect")]
            assert min(phases) >= 0 and sum(phases) == sample["cleanup_ns"]
            assert waits <= phases[1]
            assert sample["cleanup_cpu_valid"] in (0, 1)
            if not sample["cleanup_cpu_valid"]:
                assert sample["cleanup_release_cpu_ns"] == 0
            assert min(sample[k] for k in ("first_cut_ns", "second_cut_ns",
                       "first_receipt_ns", "second_receipt_ns", "cleanup_ns")) > 0
            for side in ("first", "second"):
                assert sample[f"{side}_stage_ns"] > 0 and sample[f"{side}_pending_sync_ns"] == 0
            assert sample["second_stage_launch_ns"] > 0
            assert sample["second_stage_ns"] <= sample["second_retain_ns"]
        assert sample["first_stage_launch_ns"] == sample["first_stage_join_ns"] == 0
        # A failed boundary may still publish a cut after the worker joins.
        # Its measured parts must reconcile even when the receipt never finished.
        for side in ("first", "second"):
            cut = [sample[f"{side}_{name}_ns"] for name in ("copies", "replay", "project", "retain")]
            assert min(cut) >= 0 and sum(cut) == sample[f"{side}_cut_ns"], sample
            sizes, commits = set(), set()
            for role in ("local", "origin", "controller"):
                prefix = f"{side}_{role}_"
                parts = [sample[prefix + key + "_ns"] for key in ("write", "sync", "readback", "other")]
                assert min(parts) >= 0 and sum(parts) == sample[prefix + "elapsed_ns"] <= cut[0], sample
                sizes.add(sample[prefix + "bytes"])
                commits.add(sample[prefix + "commits"])
            assert len(sizes) == len(commits) == 1, sample
            # Even the capacity fixture fits in one 8192-row snapshot.
            assert commits == {int(bool(cut[0]))}, sample
            assert min(sizes) > 0 if cut[0] else sizes == {0}, sample
            retained = [sample[f"{side}_{name}_ns"] for name in (
                "owner_check", "proof_encode", "proof_publish", "file_bind",
                "proof_check", "owner_recheck", "file_register", "stage_launch", "stage_join")]
            assert min(retained) >= 0 and sum(retained) == sample[f"{side}_retain_ns"], sample
            publication = [sample[f"{side}_proof_{name}_ns"] for name in (
                "open", "write", "sync", "close", "directory")]
            assert min(publication) >= 0 and sum(publication) == sample[f"{side}_proof_publish_ns"], sample
            calls = (sample[f"{side}_submit_calls"], sample[f"{side}_lookup_calls"])
            # In a fresh directory even a held lookup follows a successful link.
            pending = [sample[f"{side}_pending_{name}_ns"] for name in (
                "encode", "open", "write", "sync", "close", "link")]
            assert min(pending) >= 0 and sum(pending) == sample[f"{side}_pending_ns"], sample
            assert (sum(pending) > 0) == (calls == (1, 1)), sample
            if term % 2:
                assert calls == (0, 0), sample
            if sample[f"{side}_receipt_ns"]:
                # These runs start in a fresh directory, without a prior intent.
                assert calls == (1, 1), sample
                phases = [sample[f"{side}_{name}_ns"] for name in ("intent", "write", "lookup", "verify")]
                assert min(phases) >= 0 and sum(phases) == sample[f"{side}_receipt_ns"], sample
                assert sum(pending) == sample[f"{side}_write_ns"], sample
                lookup = [sample[f"{side}_lookup_{name}_ns"] for name in
                          ("open", "sync", "close", "read", "stamp", "resolve")]
                assert min(lookup) >= 0 and sum(lookup) == sample[f"{side}_lookup_ns"], sample
                assert lookup[1] > 0 and lookup[3] > 0, sample
                assert sample[f"{side}_blocks"] > 0, sample
    return samples


def check_turnover(result):
    # Only the last pair drains without preparing another successor.
    assert result["turnovers"] == result["days"] - 1
    assert 3 <= result["turn_term"] < result["segments"] and result["turn_term"] % 2 == 1
    parts = [result[f"turn_{part}_ns"] for part in ("close", "cleanup", "prepare")]
    assert min(parts) > 0 and sum(parts) == result["turn_max_ns"]


def rolling(root, capacity):
    days = 50
    rounds, lots = (250, 1) if capacity else (4, 2)
    options = dict(rounds=rounds, depth=32, mixed=0, budget_mib=8192,
                   order_slots=500000) if capacity else {}
    cmd = command(root, days, test=None if capacity else "fixture", **options)
    # Keep CPU placement and partial progress on a failed boundary as well.
    result = subprocess.run(cmd, text=True, capture_output=True, timeout=480)
    print(result.stderr, file=sys.stderr, end="", flush=True)
    if result.returncode:
        print(result.stdout, flush=True)
        result.check_returncode()
    samples = timeline(result.stderr, 101, rounds * 8, 250)
    output = result.stdout.splitlines()
    if output[0].startswith("allowed_cpus="):
        print(output.pop(0), flush=True)
    current, balance = date(2024, 11, 28), 10**15
    opened = 2 * 2 * rounds * lots
    for i, line in enumerate(output[:days]):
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
    print("\n".join(output[days:]), flush=True)
    result = fields(output[-1], "rolling_completed")
    diagnostics(output[days:-1], 8, result["orders"])
    assert result["days"] == days and result["segments"] == result["receipts"] == 100
    assert result["history_days"] == days and result["history_keys"] == 4
    assert result["slots"] == result["peak_live"] == 3 and result["active_tail"] == 1
    assert result["lookups"] == 300 and result["recovered"] == 1
    assert result["settled"] == 8 * rounds * 100 and result["orders"] == 8 * rounds * 101
    assert result["recovery_ns"] > 0 and result["peak_rss_bytes"] and result["files_bytes"]
    assert result["samples"] == result["orders"] and result["active_samples"] <= result["orders"]
    check_turnover(result)
    assert result["early_seals"] == sum(
        s[side + "_primary_early_seal"] for s in samples for side in ("first", "second"))
    assert 0 <= result["early_seals"] <= result["segments"]
    assert result["cleanups"] == days and result["cleanup_max_ns"] > 0
    assert result["prepare_max_ns"] >= result["prepare_p99_ns"] > 0
    assert result["rotations"] == 100 and result["rotation_max_ns"] >= result["rotation_p99_ns"] > 0
    assert result["boundaries"] == result["rotations"]
    assert result["boundary_max_ns"] >= result["boundary_p99_ns"] >= result["rotation_p99_ns"]
    assert result["boundary_max_ns"] >= result["rotation_max_ns"]
    assert 0 <= result["wakeup_p99_ns"] <= result["wakeup_p999_ns"] <= result["wakeup_p9999_ns"]
    assert result["wakeup_p9999_ns"] <= result["wakeup_max_ns"]
    assert result["wakeup_p50_ns"] <= result["wakeup_p99_ns"]
    assert 0 <= result["wakeup_over_1ms"] <= result["plan_d_over_1ms"] <= result["orders"]
    assert result["wakeup_p50_ns"] <= result["plan_d_p50_ns"] <= result["plan_d_p99_ns"]
    assert result["wakeup_p99_ns"] <= result["plan_d_p99_ns"] <= result["plan_d_p999_ns"]
    assert result["wakeup_p999_ns"] <= result["plan_d_p999_ns"] <= result["plan_d_max_ns"]
    assert result["wakeup_max_ns"] <= result["plan_d_max_ns"]
    assert bool(result["plan_d_over_1ms"]) == (result["plan_d_max_ns"] > 1_000_000)
    assert bool(result["wakeup_over_1ms"]) == (result["wakeup_max_ns"] > 1_000_000)
    index = result["plan_d_index"]
    assert 0 <= index < result["orders"] and result["plan_d_term"] == index // (8 * rounds) + 1
    assert result["plan_d_binding"] == index % 8
    times = [result[f"plan_d_{key}_ns"] for key in ("due", "a", "b", "c", "d")]
    assert times == sorted(times) and times[-1] - times[0] == result["plan_d_max_ns"]
    assert result["refused"] == result["frozen"] == 0
    assert 0 < result["BC_p99_ns"] <= result["AC_p99_ns"] <= result["AD_p99_ns"]
    assert result["max_queue_ns"] > 0 and 0 <= result["backlog_peak"] < result["orders"]
    assert not list(root.glob("segments/*/.stage"))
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
        from daily_rolling_receipts import check_receipts
        check_receipts(root)


def extended_history(root):
    # One order per segment crosses the default 512-day correction window
    # with fewer total orders than the regular functional scenario.
    days = 513
    cmd = command(root, days, accounts=1, strategies=1, contracts=1, rounds=1,
                  depth=1, interval_us=0, mixed=0)
    lines = subprocess.check_output(cmd, text=True, timeout=210).splitlines()
    result = fields(lines[-1], "rolling_completed")
    assert result["history_keys"] == 1 and result["history_days"] == result["days"] == days
    assert result["recovered"] == 1 and result["orders"] == 2 * days + 1
    assert result["lookups"] == 6 * days and result["boundaries"] == 2 * days
    diagnostics(lines[days:-1], 1, result["orders"])

    # The quote samples fit, but the full per-key financial histories do not.
    small = root.with_name("history_budget")
    cmd = command(small, days, accounts=8, strategies=1, contracts=6, rounds=1,
                  depth=1, interval_us=0, mixed=0, budget_mib=40)
    run = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
    assert run.returncode == 1 and "rolling workload budget" in run.stderr and not small.exists(), run


def check_boundary(stderr, term, closing):
    samples = timeline(stderr, term, 32, 0, complete=False)
    boundary, = [line for line in stderr.splitlines() if line.startswith("rolling_boundary ")]
    row = dict(pair.split("=") for pair in boundary.split()[1:])
    assert int(row["term"]) == term and int(row["closing"]) == closing
    assert (row["close_stage"] != "idle") == bool(closing)
    assert int(row["stalled_samples"]) >= int(row["stalled_events"]) >= 0
    assert int(row["stalled_ns"]) >= 0
    # A producer may still advance between the monitor and the window scan.
    # Verify each window's own accounting without subtracting different snapshots.
    windows = [fields(line, "rolling_writer") for line in stderr.splitlines()
               if line.startswith("rolling_writer ")]
    assert len(windows) == len({w["segment"] for w in windows}) == term
    for w in windows:
        assert 0 <= w["in_flight"] <= 64 and w["queued"] >= 0
        assert w["published"] == w["confirmed"] + w["in_flight"] + w["queued"]
        assert not w["failed"] and w["published"] == w["confirmed"] + w["gap"]
        assert 0 <= w["standby_confirmed"] <= w["published"]
        assert 0 <= w["verified"] <= w["published"]
    return samples


def late_first_business(root):
    run = subprocess.run(command(root, 2, test="late-first-business", interval_us=0),
                         capture_output=True, text=True, timeout=30)
    assert run.returncode == 0, run.stderr[-1000:]
    samples = timeline(run.stderr, 5, 32, 0)
    assert samples[0]["gap"] >= 96
    for side in ("first", "second"):
        assert samples[1][side + "_primary_early_seal"] == 1, side
        assert samples[1][side + "_primary_verified"] == 103
    assert "recovered=1 frozen=0" in run.stdout


def held_business(root):
    # The actual second primary synchronizes its configuration first.
    # The next batch stays unconfirmed through the third-slot fence.
    run = subprocess.run(command(root, 2, test="hold-second-business", interval_us=0),
                         capture_output=True, text=True, timeout=30)
    assert run.returncode == 1 and "rolling segment credits exhausted" in run.stderr, run
    samples = timeline(run.stderr, 3, 32, 0, complete=False)
    assert "rolling_boundary term=3 closing=0 cleanup=1 prepared=0" in run.stderr
    assert "cleanup_stage=primary_seal" in run.stderr
    assert "rolling_stopped completed=96 refused=0" in run.stderr and "frozen=1" in run.stderr
    live, = [fields(line, "rolling_writer") for line in run.stderr.splitlines()
             if line.startswith("rolling_writer ")]
    assert live["segment"] == 9 and not live["failed"]
    pair = samples[1]
    assert pair["cleanup_ns"] == samples[2]["prepared_ns"] == 0
    # The injected sync still executes, and its wait is part of the observed call.
    assert pair["second_primary_sync_calls"] >= 2
    assert pair["second_primary_longest_sync_ns"] > 0
    assert pair["gap"] >= 96  # All 32 quote, submit, fill triples still outstanding.
    for side in ("first", "second"):
        assert pair[f"{side}_primary_verified"] == pair[f"{side}_primary_published"] == 103
        assert pair[f"{side}_submit_calls"] == pair[f"{side}_lookup_calls"] == 1
    assert "rolling_completed" not in run.stdout and not (root / "manifest").exists()
    assert not (root / "new").exists() and not (root / "segments/3").exists()


def replaced_directory(root):
    run = subprocess.run(command(root, 2, test="replace-directory", interval_us=0),
                         capture_output=True, text=True, timeout=30)
    assert run.returncode == 1 and "reserved segment directory" in run.stderr, run
    assert "frozen=1" in run.stderr and "rolling_completed" not in run.stdout
    assert not list((root / "segments/2").iterdir())
    assert not list((root / "detached-directory").iterdir())
    assert not (root / "manifest").exists() and not (root / "new").exists()
    for name in ("pending", "committed", "settlement-v1-*"):
        assert not list(root.glob(f"segments/*/{name}"))


def held_release(root):
    # All four seals are complete, but the retired pair still owns its slots.
    run = subprocess.run(command(root, 2, test="hold-release", interval_us=0),
                         capture_output=True, text=True, timeout=30)
    assert run.returncode == 1 and "rolling segment credits exhausted" in run.stderr, run
    assert "rolling_boundary term=3 closing=0 cleanup=1 prepared=0" in run.stderr
    assert "cleanup_stage=release" in run.stderr
    assert "rolling_stopped completed=96 refused=0" in run.stderr and "frozen=1" in run.stderr
    samples = timeline(run.stderr, 3, 32, 0, complete=False)
    pair = samples[1]
    for side in ("first", "second"):
        assert pair[f"{side}_primary_verified"] == pair[f"{side}_primary_published"] == 103
        assert pair[f"{side}_submit_calls"] == pair[f"{side}_lookup_calls"] == 1
    assert pair["first_replica_attempt"] == 1
    assert pair["first_replica_final"] == pair["first_replica_published"] == 103
    assert pair["cleanup_release_ns"] > 0 and pair["cleanup_seal_ns"] > 0
    assert pair["cleanup_notice_ns"] == pair["cleanup_collect_ns"] == 0
    assert pair["cleanup_ns"] == samples[2]["prepared_ns"] == 0
    assert "rolling_completed" not in run.stdout and not (root / "manifest").exists()
    assert not (root / "new").exists() and not (root / "segments/3").exists()


def held_cut(root, side):
    # Do not depend on the host filesystem taking longer than a live window.
    run = subprocess.run(command(root, 2, test=f"hold-{side}-cut", interval_us=0),
                         capture_output=True, text=True, timeout=30)
    assert run.returncode == 1 and "rolling segment credits exhausted" in run.stderr, run
    samples = check_boundary(run.stderr, 3, 1)
    stage = "first_wait" if side == "first" else "second_cut"
    assert f"close_stage={stage} receipt_phase=idle" in run.stderr
    assert f"{side}_cut_phase=held" in run.stderr, run.stderr[-1200:]
    if side == "first":
        assert "second_cut_phase=ready" in run.stderr
    assert "rolling_boundary term=3 closing=1 cleanup=0 prepared=0" in run.stderr
    assert "rolling_stopped completed=96 refused=0" in run.stderr and "frozen=1" in run.stderr
    # After fencing, joining can still finish the two valid cold receipts.
    # It must not return either credit to the owner or start segment four.
    pair = samples[1]
    assert pair["cleanup_ns"] == samples[2]["prepared_ns"] == 0
    for index, part in enumerate(("first", "second"), 1):
        segment = root / "segments" / str(index)
        assert (segment / "pending").samefile(segment / "committed")
        assert not (segment / ".stage").exists()
        assert pair[f"{part}_submit_calls"] == pair[f"{part}_lookup_calls"] == 1
        assert pair[f"{part}_blocks"] > 0 and pair[f"{part}_receipt_ns"] > 0
    for name in ("settlement-v1-*", "pending", "committed"):
        assert sorted(p.parent.name for p in root.glob(f"segments/*/{name}")) == ["1", "2"]
    assert "rolling_completed" not in run.stdout and not (root / "new").exists()
    assert not (root / "manifest").exists() and not (root / "segments/4").exists()


def held_receipt(root, rounds=4, *, side="first"):
    # Hold one lookup after linking the receipt. With segment 15 occupying
    # the third slot, even two committed files cannot admit segment 16.
    run = subprocess.run(command(root, 8, test=f"hold-{side}-receipt", interval_us=0,
                                 rounds=rounds, depth=min(rounds, 32), budget_mib=8192, mixed=0),
                         capture_output=True, text=True, timeout=60)
    assert run.returncode == 1 and "rolling segment credits exhausted" in run.stderr, run
    samples = timeline(run.stderr, 15, 8 * rounds, 0, complete=False)
    assert "rolling_boundary term=15 closing=1 cleanup=0 prepared=0" in run.stderr, run
    assert f"close_stage={side}_receipt receipt_phase=lookup_held" in run.stderr, run
    assert "first_cut_phase=ready second_cut_phase=ready" in run.stderr
    assert f"rolling_stopped completed={120 * rounds} refused=0" in run.stderr and "frozen=1" in run.stderr
    pair = samples[13]
    assert pair["cleanup_ns"] == samples[14]["prepared_ns"] == 0
    assert pair["first_submit_calls"] == pair["first_lookup_calls"] == 1
    second = side == "second"
    assert pair["second_submit_calls"] == pair["second_lookup_calls"] == int(second)
    assert (pair["first_receipt_ns"] > 0) == second
    assert (pair["first_blocks"] > 0) == second
    assert pair["second_receipt_ns"] == pair["second_blocks"] == 0
    for name in ("open", "sync", "close", "read", "stamp", "resolve"):
        assert pair[f"{side}_lookup_{name}_ns"] == 0
    assert "rolling_completed" not in run.stdout and not (root / "new").exists()
    assert not (root / "manifest").exists() and not (root / "segments" / "15").exists()
    # The second stage may exist while the first lookup is held. It must
    # never be mistaken for a delivery or allow retirement.
    assert (root / "segments/14/.stage").exists() == (not second)
    expected = list(range(1, 15 if second else 14))
    for name in ("committed", "pending", "settlement-v1-*"):
        assert sorted(int(p.parent.name) for p in root.glob(f"segments/*/{name}")) == expected
    # Each segment advances one generation, starting at 7. Only the held
    # receipt may be reported as unresolved when the worker exits.
    pending = [line for line in run.stderr.splitlines() if line.startswith("settlement pending ")]
    assert pending == [f"settlement pending generation={expected[-1] + 6}"], pending


def denied_second_stage(root):
    # The projection and proof are available but the second worker has no
    # image budget. Neither segment may acquire an intent in this case.
    run = subprocess.run(command(root, 2, test="deny-second-stage", interval_us=0),
                         capture_output=True, text=True, timeout=30)
    assert run.returncode == 1 and "rolling admission closed frozen=1" in run.stderr, run
    assert "rolling second receipt stage" in run.stderr, run
    assert (root / "segments.control/2.proof").is_file()
    assert (root / "segments/1/.stage").is_file()
    assert not (root / "segments/2/.stage").exists()
    for name in ("pending", "committed", "settlement-v1-*"):
        assert not list(root.glob(f"segments/*/{name}"))
    samples = timeline(run.stderr, 3, 32, 0, complete=False)
    for row in samples:
        for side in ("first", "second"):
            assert row[f"{side}_submit_calls"] == row[f"{side}_lookup_calls"] == 0
    assert not (root / "manifest").exists() and not (root / "new").exists()


def replaced_bound_proof(root, phase="bound"):
    run = subprocess.run(command(root, 2, test=f"replace-{phase}-proof", interval_us=0),
                         capture_output=True, text=True, timeout=30)
    original = root / "segments.control/2.original"
    proof = root / "segments.control/2.proof"
    assert original.read_bytes() == proof.read_bytes() and not original.samefile(proof)
    assert run.returncode == 1 and "rolling admission closed frozen=1" in run.stderr, run
    if phase == "bound":
        assert "rolling proof changed before registration" in run.stderr, run.stderr
    # Once registered, either the supervisor or the delivery worker can notice first.
    assert not (root / "manifest").exists() and not run.stdout.count("rolling_day ")
    assert not list(root.glob("segments/*/settlement-v1-*"))
    assert not list(root.glob("segments/*/pending"))
    assert not list(root.glob("segments/*/committed"))


def replaced_stage(root):
    run = subprocess.run(command(root, 2, test="replace-stage", interval_us=0),
                         capture_output=True, text=True, timeout=30)
    assert run.returncode == 1 and "rolling admission closed frozen=1" in run.stderr, run
    assert run.stderr.count("settlement pending generation=7") == 1
    # Unlike the held-lookup cases, publication failed before any pending link.
    samples = [fields(line, "rolling_timing") for line in run.stderr.splitlines()
               if line.startswith("rolling_timing ")]
    assert [row["term"] for row in samples] == [1, 2, 3]
    pair = samples[1]
    assert pair["first_pending_ns"] == 0 and pair["second_receipt_ns"] == 0
    assert pair["first_stage_ns"] > 0 and pair["first_receipt_ns"] == 0
    assert pair["first_submit_calls"] == pair["first_lookup_calls"] == 1
    assert pair["second_submit_calls"] == pair["second_lookup_calls"] == 0
    assert len(list(root.glob("segments/*/settlement-v1-*"))) == 1
    assert (root / "segments/1/.stage").is_file()
    assert (root / "segments/2/.stage").is_file()
    for name in ("pending", "committed"):
        assert not list(root.glob(f"segments/*/{name}"))
    assert not (root / "manifest").exists() and not (root / "new").exists()


def missed_barrier(root):
    # The next segment is never prepared. Revoke the first window and
    # stop before the second quote batch, even with enforcement disabled.
    cmd = command(root, 2, test="hold-next", interval_us=0)
    run = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
    assert run.returncode == 1 and "rolling successor missed barrier" in run.stderr, run
    check_boundary(run.stderr, 1, 0)
    assert "rolling_stopped completed=32 refused=0" in run.stderr and "frozen=1" in run.stderr, run
    assert "rolling_completed" not in run.stdout and not (root / "new").exists(), run
    assert not (root / "manifest").exists() and not list(root.glob("segments/*/committed"))
    # Keep the first pair in retirement. Complete all in-flight reports
    # in segment three but never open a fourth window or publish a restart.
    busy = root.with_name("busy")
    run = subprocess.run(command(busy, 2, test="hold-close", interval_us=0),
                         capture_output=True, text=True, timeout=15)
    assert run.returncode == 1 and "rolling segment credits exhausted" in run.stderr, run
    check_boundary(run.stderr, 3, 1)
    assert "rolling_stopped completed=96 refused=0" in run.stderr and "frozen=1" in run.stderr, run
    assert "rolling_completed" not in run.stdout and not (busy / "new").exists(), run
    assert not (busy / "manifest").exists() and not (busy / "segments" / "3").exists()
    cleanup = root.with_name("cleanup")
    run = subprocess.run(command(cleanup, 2, test="hold-cleanup", interval_us=0),
                         capture_output=True, text=True, timeout=15)
    assert run.returncode == 1 and "rolling segment credits exhausted" in run.stderr, run
    timeline(run.stderr, 3, 32, 0, complete=False)
    assert "rolling_boundary term=3 closing=0 cleanup=1 prepared=0" in run.stderr
    assert "rolling_stopped completed=96 refused=0" in run.stderr and "frozen=1" in run.stderr
    assert "rolling_completed" not in run.stdout and not (cleanup / "new").exists()
    assert not (cleanup / "manifest").exists() and not (cleanup / "segments" / "3").exists()
    large = root.with_name("large-fixture")
    run = subprocess.run(command(large, 50, rounds=250, budget_mib=8192),
                         capture_output=True, text=True, timeout=15)
    assert run.returncode == 1 and "rolling fixture too large" in run.stderr and not large.exists(), run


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


def lost_primary(root, fault):
    # The third segment's primary can still write to the open descriptor.
    # Both receipts succeed, but sealing reopens the missing path.
    run = subprocess.run(command(root, 5, test=fault, interval_us=0),
                         capture_output=True, text=True, timeout=15)
    assert run.returncode == 1 and "rolling primary seal" in run.stderr and "frozen=1" in run.stderr, run
    assert "rolling_completed" not in run.stdout and not (root / "new").exists(), run
    assert (root / "detached").is_file() and not (root / "generation-9").exists()
    # The first primary in the second pair loses its file. Do not report
    # the unvisited second primary as sealed or reuse the previous pair.
    failed, = [fields(line, "rolling_timing") for line in run.stderr.splitlines()
               if line.startswith("rolling_timing term=4 ")]
    assert failed["first_primary_published"] > 0 and failed["first_primary_verified"] == 0
    if fault == "lost-primary":
        assert failed["first_primary_early_seal"] == failed["first_primary_recheck_ns"] == 0
    assert failed["cleanup_ns"] == 0
    assert all(value == 0 for key, value in failed.items() if key.startswith("second_primary_"))
    stopped = next(line for line in run.stderr.splitlines() if line.startswith("rolling_stopped "))
    assert 4 * 32 <= fields(stopped, "rolling_stopped")["completed"] <= 5 * 32, run
    assert all((root / "segments" / str(n) / "committed").is_file() for n in range(1, 5))
    assert not (root / "segments" / "5").exists() and not (root / "manifest").exists()


with tempfile.TemporaryDirectory() as folder:
    base = Path(folder)
    if sys.argv[2:] == ["--history"]:
        extended_history(base / "history")
        sys.exit(0)
    assert sys.argv[2:] in ([], ["--capacity"], ["capacity"])
    capacity = bool(sys.argv[2:])
    rolling(base / "long", capacity)
    if not capacity:
        for side in ("first", "second"):
            held_cut(base / f"{side}-cut", side)
        held_receipt(base / "first-lookup")
        held_receipt(base / "second-lookup", side="second")
        for phase in ("bound", "registered"):
            replaced_bound_proof(base / phase, phase)
        replaced_stage(base / "replaced")
        denied_second_stage(base / "denied")
        missed_barrier(base / "blocked")
        missing(base / "receipt", "segments/1/committed")
        missing(base / "proof", "segments.control/2.proof")
        lost_primary(base / "primary-seal", "lost-primary")
        lost_primary(base / "late-loss", "lost-after-publish")
        late_first_business(base / "late-first")
        held_business(base / "blocked-business")
        held_release(base / "blocked-release")
        replaced_directory(base / "replaced-directory")
        for name, days, options in [("slots", 5, {"slots": 2}), ("days", 0, {}),
                                    ("disk", 5, {"min_disk": 2**63})]:
            run = subprocess.run(command(base / name, days, **options), capture_output=True,
                                 text=True, timeout=30)
            assert run.returncode == 1 and not (base / name / "primary").exists(), run
