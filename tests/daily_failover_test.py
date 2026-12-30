"""Real owner loss, IPC deadlines and exact continuation of outstanding orders."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile
import time


def fields(line, tag):
    print(line.rstrip(), flush=True)
    name, *parts = line.split()
    assert name == tag
    return {k: int(v) for k, v in (part.split("=") for part in parts)}


def run(base, name, *, kill=0, fault=None, mutate=None, warm=True, big=False, every=0, slots=3, primary=False):
    root = base / name
    config = base / (name + ".cfg")
    options = dict(accounts=2, strategies=2, contracts=2, rounds=25001 if big else 12,
                   depth=32 if big else 2, slots=slots, segments=2, mixed=1, day=20241128,
                   next_day=20241129, order_slots=500000 if big else 16,
                   interval_us=250 if big else 1000, budget_mib=65536 if big else 8192,
                   daily=1, owner_losses=3, carry=1, checkpoint=int(warm), kill_after=kill)
    if primary:
        options.update(owner_losses=1, carry=0)
    if every:
        options["checkpoint_every"] = every
    if fault in ("partial", "stall"):
        options["silence_ms"] = 250
    if fault == "resume-stall":
        # The first owner leaves more outstanding reports than the IPC pipe
        # can hold. Its successor validates and then stops reading them.
        options.update(depth=128, rounds=390, order_slots=1024, silence_ms=500,
                       interval_us=0, checkpoint=0)
    if fault in ("disk", "local-disk"):
        options["min_disk"] = 2**64 - 1
    if fault == "local-disk":
        options.update(owner_losses=0, checkpoint=0, carry=0)
    config.write_text("".join(f"{k}={v}\n" for k, v in options.items()))
    # Small positive loss cases require an already established writer. The
    # capacity run still interrupts --run without any fixture coordination.
    mode = fault or ("after-sync" if kill and not big else None)
    inject = mode in ("gap", "partial", "stall", "resume-stall", "writer", "checkpoint",
                      "replace-writer", "missing-identity", "lost-prior", "before-sync", "after-sync")
    args = [sys.argv[1], "--test-daily-loss" if inject else "--run", root, config]
    if inject:
        args.append(mode)
    start = time.monotonic()
    if fault:
        result = subprocess.run(args, text=True, input="--resume-daily\n" * 3,
                                capture_output=True, timeout=15)
        print(name, result.stderr.strip(), flush=True)
        assert result.returncode == 1 and "frozen=1" in result.stderr
        assert "daily_resumed" not in result.stdout and not (root / "continuation").exists()
        if fault == "local-disk":
            assert "daily_fenced frozen=1" in result.stderr and "daily supervisor blocked" in result.stderr
            assert not result.stdout
        elif fault == "resume-stall":
            assert result.stdout.count("daily_ready ") == 1, result.stdout
            assert "owner pipe timeout" in result.stderr, result.stderr
        elif fault in ("partial", "stall"):
            assert "timeout" in result.stderr and time.monotonic() - start < 8
        elif fault == "checkpoint":
            assert int(re.search(r"daily_stopped frozen=1 orders=(\d+)", result.stderr)[1]) < 88
        elif fault == "writer":
            assert "daily storage unavailable writer_failed" in result.stderr
            assert "daily_ready " not in result.stdout and (root / "primary").is_dir()
            assert not (root / "cut-1/manifest").exists()
        elif fault == "before-sync":
            assert result.stdout.count("daily_ready ") == 2
            assert f"daily_stopped frozen=1 orders={kill} " in result.stderr
            assert "unconfirmed writer: no synchronized prefix" in result.stderr
            assert "daily_fenced frozen=1 working=15" in result.stderr
            assert (root / "cut-2/new").stat().st_size > 0
            assert not (root / "cut-3/manifest").exists() and not (root / "cut-3/new").exists()
        elif fault == "replace-writer":
            assert "unconfirmed writer: identity or length changed" in result.stderr
            original = root / ("original-writer" if primary else "cut-3/original-writer")
            replaced = root / ("primary" if primary else "cut-2/new")
            assert original.stat().st_size and not original.samefile(replaced)
            assert original.read_bytes() == replaced.read_bytes()
            assert not (original.parent / "new").exists()
            assert not (original.parent / "manifest").exists()
        elif fault == "lost-prior":
            assert result.stdout.count("daily_ready ") == 2
            assert "lost predecessor evidence" in result.stderr
            assert (root / "cut-3/withdrawn").is_file() and not (root / "cut-3/manifest").exists()
        elif fault == "missing-identity":
            assert "missing writer identity" in result.stderr
            assert (root / "cut-2/new").stat().st_size and not (root / "cut-3/manifest").exists()
        elif fault == "gap":
            assert "unverified loss boundary" in result.stderr
        return
    with subprocess.Popen(args, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE if mutate == "settlement" else None) as p:
        for i in range(3):
            line = p.stdout.readline()
            assert line, (name, "owner stopped before daily_ready", i + 1, p.poll())
            ready = fields(line, "daily_ready")
            assert ready["term"] == i + 1 and ready["carried"] == i * 8
            assert ready["unexpected"] == int(bool(kill) and i == 2)
            if i:
                assert all(ready[f"prior_T{j}_ns"] > 0 for j in range(1, 8))
            if i == 2:
                assert ready["orders"] == (kill or (options["rounds"] - 1) * 8)
                assert ready["working"] >= 8
                if mutate == "settlement":
                    (root / "settlement").mkdir()
                elif mutate == "restamp":
                    # The sealed proof is immutable, even if its bytes still agree.
                    # Do not learn new metadata when the next owner is created.
                    target = root / "cut-3/copy"
                    before = target.stat()
                    os.utime(target, ns=(before.st_atime_ns, before.st_mtime_ns - 2_000_000_000))
                    assert target.stat().st_mtime_ns != before.st_mtime_ns
                elif mutate:
                    target = root / ("cut-2/new" if mutate == "writer" else "cut-3/" + mutate)
                    assert target.is_file() and target.stat().st_size
                    with target.open("ab") as output:
                        output.write(b"x")
            p.stdin.write("--resume-daily\n")
            p.stdin.flush()
        out, err = p.communicate(timeout=420 if big else 20)
        if mutate == "settlement":
            # Two slots await the receipt before installing a replacement
            # window. Three slots may already have used the next window.
            assert p.returncode == 1 and not out, (p.returncode, out, err)
            assert "daily_fenced frozen=1" in err and "settlement directory" in err, err
            assert not (root / "settlement/committed").exists()
            return
        if mutate:
            assert p.returncode == 1 and not out
            assert not (root / "cut-3/new").exists() and not (root / "continuation").exists()
            return
        assert p.returncode == 0
        summary = fields(out, "daily_resumed")
        assert summary["orders"] == 16 * options["rounds"] and summary["lots"] == 2 * summary["orders"]
        assert summary["late"] == 8 and summary["carried"] == 16
        assert summary["new"] + ready["orders"] == summary["orders"]
        parts = ("detect_ns", "revoke_ns", "evidence_ns", "approval_wait_ns", "T7_ns")
        assert summary["interruption_ns"] == sum(summary[key] for key in parts)
        assert summary["unexpected"] == int(bool(kill))
        if kill:
            assert summary["detect_ns"] > 0
        if big:
            assert summary["slots"] == 500000 and ready["orders"] == 200000
            assert min(ready["peak"], summary["post_peak"]) >= 4000
        return summary


def lose_live_evidence(base, name, rewrite=False):
    root = base / (("rewrite-" if rewrite else "lost-") + name)
    config = base / "lost-replica.cfg"
    settings = dict(accounts=2, strategies=2, contracts=2, rounds=100, depth=2, slots=3,
                    segments=1, mixed=1, day=20241128, interval_us=1000, daily=1,
                    owner_losses=3, checkpoint=1, carry=1, budget_mib=1024)
    config.write_text("".join(f"{k}={v}\n" for k, v in settings.items()))
    with subprocess.Popen([sys.argv[1], "--run", root, config], text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
        for term in (1, 2):
            assert fields(p.stdout.readline(), "daily_ready")["term"] == term
            p.stdin.write("--resume-daily\n")
            p.stdin.flush()
        # The third owner is trading. Drop the replica after the first
        # checkpoint has started, long after the initial authority check.
        until = time.monotonic() + 15
        while not (root / "cut-3/early").exists():
            assert time.monotonic() < until and p.poll() is None
            time.sleep(.005)
        target = root / "cut-2" / name
        if rewrite:
            # Keep the inode, length and mtime. The affected generation
            # must stop before it can publish a new recovery manifest.
            before = target.stat()
            with target.open("r+b") as f:
                first = f.read(1)
                f.seek(0)
                f.write(bytes([first[0] ^ 1]))
            os.utime(target, ns=(before.st_atime_ns, before.st_mtime_ns))
            after = target.stat()
            assert after.st_ino == before.st_ino and after.st_size == before.st_size
            assert after.st_mtime_ns == before.st_mtime_ns
        else:
            target.rename(root / "detached")
            if name == "new":
                # Identical bytes on another inode do not replace the writer.
                target.write_bytes((root / "detached").read_bytes())
        out, err = p.communicate(timeout=15)
        assert p.returncode == 1 and "daily supervisor blocked" in err and not out, (out, err)
        assert not (root / "cut-3/manifest").exists()
        assert not (root / "continuation").exists()


with tempfile.TemporaryDirectory() as work:
    base = Path(work)
    if sys.argv[2:] == ["capacity"]:
        proof = run(base, "capacity", kill=200000, big=True)
        assert proof["checkpoints"] == 2 and proof["prefix_rows"] and proof["delta_rows"]
    else:
        for name in ("copy", "origin", "manifest"):
            lose_live_evidence(base, name, rewrite=True)
        lose_live_evidence(base, "copy")
        lose_live_evidence(base, "new")
        for fault in ("stall", "partial", "resume-stall", "disk", "local-disk", "writer", "checkpoint", "gap"):
            run(base, fault, kill=75 if fault == "gap" else 0, fault=fault)
        for file in ("writer", "copy", "origin", "early", "manifest", "restamp"):
            run(base, "bad-" + file, kill=75, mutate=file)
        run(base, "replace-primary", kill=75, fault="replace-writer", primary=True)
        run(base, "replace-new", kill=75, fault="replace-writer")
        run(base, "missing-identity", kill=75, fault="missing-identity")
        run(base, "lost-prior", kill=75, fault="lost-prior")
        for slots in (2, 3):
            run(base, f"settlement-{slots}", slots=slots, mutate="settlement")
        assert run(base, "before", kill=55)["prefix_rows"] == 0
        cold = run(base, "cold", kill=75, warm=False)
        delta = run(base, "middle", kill=75)
        assert delta["checkpoints"] == 1 and delta["prefix_rows"] > 0
        assert delta["prefix_rows"] + delta["delta_rows"] == cold["delta_rows"]
        for path in ("continuation", "continuation-2", "settlement/committed"):
            assert (base / "cold" / path).read_bytes() == (base / "middle" / path).read_bytes()
        after = run(base, "after", kill=87)
        assert after["checkpoints"] == 2 and after["prefix_rows"] and after["delta_rows"]
        assert run(base, "planned")["checkpoints"] == 2
        run(base, "unconfirmed", kill=87, every=12, fault="before-sync")
        rolling = run(base, "rolling", kill=87, every=12)
        assert rolling["checkpoints"] >= 2 and rolling["delta_rows"] and rolling["prefix_rows"]
        assert len(list((base / "rolling/cut-3").glob("prefix-*"))) == 1
