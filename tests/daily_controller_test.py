"""Offline owner loss. Only the surviving application can grant continuation."""
from pathlib import Path
import subprocess
import sys
import tempfile


def fields(line, tag):
    print(line.strip(), flush=True)
    head, *items = line.split()
    assert head == tag
    return {key: int(value) for key, value in (item.split("=") for item in items)}


def exercise(root, mode, fault=None):
    command = [sys.argv[1], "--daily-controller", str(root), mode]
    with subprocess.Popen(command, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as p:
        ready = fields(p.stdout.readline(), "daily_ready")
        big = mode == "capacity"
        assert ready["orders"] == (200000 if big else 24)
        if big:
            assert ready["peak"] >= 4000
        if fault == "replace":
            path = root / "manifest"
            path.rename(root / "old")
            path.write_bytes((root / "old").read_bytes())
        if fault in ("origin", "copy", "manifest"):
            with (root / fault).open("ab") as file:
                file.write(b"x")
        output, _ = p.communicate("deny\n" if fault == "deny" else "--resume-daily\n", timeout=300)
        if fault:
            assert p.returncode == 1 and not (root / "new").exists() and not output
            return
        assert p.returncode == 0
        result = fields(output, "daily_resumed")
        assert ready["owner"] != result["owner"]
        assert result["new"] == 8 and result["slots"] == (500000 if big else 8)
        assert all(result[f"T{i}_ns"] > 0 for i in range(1, 8))
        assert result["T7_ns"] >= sum(result[f"T{i}_ns"] for i in range(1, 7))
        assert result["peak_rss_bytes"] and result["files_bytes"] > 2 * result["archive_bytes"]
        assert (root / "new").stat().st_size > 0
    assert subprocess.run(command, input="", text=True, check=False).returncode == 1


def scenario(base, name, rounds, depth, losses, checkpoint, *, capacity=False, fault=0,
             slots=3, segments=2):
    root, config = base / name, base / (name + ".cfg")
    routes = 8
    settings = dict(accounts=2, strategies=2, contracts=2, rounds=rounds, segments=segments,
                    slots=slots, interval_us=250 if capacity else 0, day=20241128,
                    next_day=20241129, depth=depth, mixed=int(not capacity), daily=1,
                    budget_mib=65536 if capacity else 8192,
                    order_slots=500000 if capacity else routes * depth,
                    owner_losses=losses, checkpoint=int(checkpoint))
    config.write_text("".join(f"{key}={value}\n" for key, value in settings.items()))
    owners = set()
    with subprocess.Popen([sys.argv[1], "--run", str(root), str(config)], text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as p:
        for i in range(1, losses + 1):
            ready = fields(p.stdout.readline(), "daily_ready")
            assert ready["term"] == i and ready["working"] == routes * depth
            assert ready["orders"] == routes * (rounds - 1 if i == losses else i * depth)
            assert ready["owner"] not in owners
            owners.add(ready["owner"])
            if fault == i:
                path = (root if i == 1 else root / f"cut-{i}") / "origin"
                with path.open("ab") as file:
                    file.write(b"x")
                out, _ = p.communicate("--resume-daily\n", timeout=30)
                assert p.returncode == 1 and not out and not (root / "continuation").exists()
                return
            p.stdin.write("--resume-daily\n")
            p.stdin.flush()
        out, _ = p.communicate(timeout=300)
        assert p.returncode == 0
        result = fields(out, "daily_resumed" if losses else "daily_completed")
        assert result["losses"] == losses and result["owner"] not in owners
        assert result["day"] == 20241129 and result["segments"] == segments
        assert result["orders"] == routes * rounds * segments
        assert result["lots"] == result["orders"] * (1 if capacity else 2)
        assert result["settled"] == routes * rounds
        recovered = routes * (rounds - 1) if losses else 0
        assert result["new"] == result["orders"] - recovered
        assert (root / "settlement" / "committed").stat().st_size
        assert (root / "continuation").stat().st_size
        for segment in range(2, segments + 1):
            assert (root / f"continuation-{segment}").stat().st_size
        if losses:
            assert result["working_peak"] == routes * depth
            assert result["delta_rows"] > 0 and result["T7_ns"] > 0
            assert (result["prefix_rows"] > 0) == checkpoint
            assert (result["checkpoint_ns"] > 0) == checkpoint
            if sys.platform.startswith("linux"):
                assert result["read_sample"] and result["recovery_read_bytes"] > 0
        if capacity:
            assert ready["orders"] == 200000 and result["new"] >= 200000
            assert result["slots"] == 500000 and min(ready["peak"], result["post_peak"]) >= 4000
        return result


def compare(base, rounds, depth):
    cold = scenario(base, "cold", rounds, depth, 3, False)
    warm = scenario(base, "warm", rounds, depth, 3, True)
    assert cold["delta_rows"] == warm["prefix_rows"] + warm["delta_rows"]
    for path in ("continuation", "continuation-2", "settlement/committed"):
        assert (base / "cold" / path).read_bytes() == (base / "warm" / path).read_bytes()


with tempfile.TemporaryDirectory() as folder:
    base = Path(folder)
    if sys.argv[2:] == ["capacity"]:
        exercise(base / "full", "capacity")
    elif sys.argv[2:] == ["lifecycle"]:
        compare(base, 2501, 16)
        scenario(base, "large", 25001, 32, 3, True, capacity=True)
    else:
        scenario(base, "normal", 10, 2, 0, False, slots=2)
        # Five segments exceed the admission watermark if previous segments'
        # already confirmed rows are still charged as outstanding.
        for slots in (5, 6):
            for losses in (0, 3):
                scenario(base, f"progress-{slots}-{losses}", 10, 2, losses, bool(losses),
                         slots=slots, segments=5)
        # A delayed idle-day rollover and four eight-order continuations
        # can land exactly on the high watermark (1 + 4 * 24 == 97).
        scenario(base, "progress-at-high", 1, 1, 0, False, slots=6, segments=6)
        compare(base, 10, 2)
        scenario(base, "failed-second", 10, 2, 3, True, fault=2)
        scenario(base, "failed-final", 10, 2, 3, True, fault=3)
        exercise(base / "ok", "smoke")
        for case in ("replace", "origin", "copy", "manifest", "deny"):
            exercise(base / case, "smoke", case)
        low = base / "low"
        assert subprocess.run([sys.argv[1], "--daily-controller", str(low), "smoke", "1"],
                              check=False).returncode == 1
        assert not (low / "primary").exists()
