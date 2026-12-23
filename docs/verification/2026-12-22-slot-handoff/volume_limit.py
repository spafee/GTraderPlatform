"""macOS offline probe. Write exclusively into a new, bounded test image."""
import errno
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def run(exe):
    with tempfile.TemporaryDirectory(prefix="gt-volume-") as tmp:
        root = Path(tmp)
        image, volume = root / "sidecar.dmg", root / "volume"
        volume.mkdir()
        subprocess.run(["hdiutil", "create", "-quiet", "-size", "32m", "-layout", "NONE",
                        "-fs", "HFS+", "-volname", "GTOffline", str(image)], check=True)
        subprocess.run(["hdiutil", "attach", "-quiet", "-nobrowse", "-mountpoint",
                        str(volume), str(image)], check=True)
        try:
            if volume.stat().st_dev == root.stat().st_dev:
                raise RuntimeError("expected a separate mounted filesystem")
            stats = os.statvfs(volume)
            if stats.f_blocks*stats.f_frsize > 32*1024*1024:
                raise RuntimeError("unexpected volume size")
            # Two independent output files share one capacity limit.
            block = bytes(65536)
            with (volume/"a").open("xb", buffering=0) as a, (volume/"b").open("xb", buffering=0) as b:
                for i in range(1024):
                    try:
                        (a if i%2 else b).write(block)
                    except OSError as exc:
                        if exc.errno != errno.ENOSPC:
                            raise
                        break
                else:
                    raise RuntimeError("missing volume limit")
                for stream in (a, b):
                    try:
                        stream.write(block)
                    except OSError as exc:
                        if exc.errno != errno.ENOSPC:
                            raise
                    else:
                        raise RuntimeError("expected both files to be capped")
                print("ENOSPC bytes", a.tell()+b.tell(), flush=True)
                subprocess.run([str(exe), "--offline-fast"], check=True, timeout=90)
        finally:
            for _ in range(5):
                if not subprocess.call(["hdiutil", "detach", "-quiet", str(volume)]):
                    break
                time.sleep(1)
            else:
                raise RuntimeError("could not detach test image")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve(strict=True))
