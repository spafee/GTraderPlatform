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


with tempfile.TemporaryDirectory() as folder:
    base = Path(folder)
    if sys.argv[2:] == ["capacity"]:
        exercise(base / "full", "capacity")
    else:
        exercise(base / "ok", "smoke")
        for case in ("replace", "origin", "copy", "manifest", "deny"):
            exercise(base / case, "smoke", case)
        low = base / "low"
        assert subprocess.run([sys.argv[1], "--daily-controller", str(low), "smoke", "1"],
                              check=False).returncode == 1
        assert not (low / "primary").exists()
