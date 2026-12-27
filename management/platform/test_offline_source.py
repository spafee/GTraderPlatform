"""One shared cutoff and one submission, including a delayed commit receipt."""
import json
from pathlib import Path
import select
import subprocess
import sys
from tempfile import TemporaryDirectory


def exercise(binary, root):
    run = root / "segment"
    args = [binary, "--offline", run, "20261201"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
        def read(command=None):
            if command:
                proc.stdin.write(command + "\n")
                proc.stdin.flush()
            assert select.select([proc.stdout], [], [], 12)[0], command
            line = proc.stdout.readline()
            assert line, f"source stopped during {command or 'startup'}"
            return json.loads(line)

        try:
            prepared = read()
            assert prepared["state"] == "prepared" and prepared["receipt"] == "0"
            assert prepared["generation"] == prepared["segment"] == 2026120100
            assert prepared["cutoff"] == prepared["published"] == prepared["archive"]
            assert prepared["verified"] == prepared["cutoff"] > 0
            assert (prepared["lots"], prepared["price"], prepared["fee"], prepared["margin"]) == (1, 99, 2, 100)
            assert read("observe") == prepared

            # Make receipt publication fail after writing the original bytes.
            # Repeated lookups must leave the staged evidence untouched.
            committed, staged = run / "committed", run / "pending"
            committed.mkdir()
            unknown = dict(prepared, state="unknown")
            assert read("submit") == unknown
            original = staged.read_bytes()
            assert original and read("resolve") == unknown
            committed.rmdir()
            assert read("resolve") == unknown and not committed.exists()
            assert staged.read_bytes() == original
            staged.rename(committed)
            stamp = committed.stat().st_mtime_ns
            confirmed = read("resolve")
            assert confirmed["receipt"] != "0"
            assert confirmed == dict(prepared, state="confirmed", receipt=confirmed["receipt"])
            assert read("resolve") == read("observe") == confirmed
            proc.stdin.write("submit\n")
            proc.stdin.close()
            assert proc.wait(timeout=10) != 0 and not proc.stdout.read()
            assert not staged.exists() and committed.stat().st_mtime_ns == stamp
            assert committed.read_bytes() == original
        finally:
            if proc.poll() is None:
                proc.kill()
    # Starting a new simulated segment over existing state must fail intact.
    result = subprocess.run(args, stdin=subprocess.DEVNULL, capture_output=True, timeout=10)
    assert result.returncode != 0 and not result.stdout
    assert committed.read_bytes() == original and not staged.exists()


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        exercise(sys.argv[1], Path(tmp))
