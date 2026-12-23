"""Probe an address-space limit in disposable children. Never change the parent."""
import errno
import json
import mmap
import os
import resource
import subprocess
import sys

MIB = 1024 * 1024
CAP = 64 * MIB
REQUEST = 80 * MIB


def probe(limited):
    if limited:
        try:
            resource.setrlimit(resource.RLIMIT_AS, (CAP, CAP))
        except (OSError, ValueError) as exc:
            return dict(status="unsupported", detail=str(exc))
        if resource.getrlimit(resource.RLIMIT_AS) != (CAP, CAP):
            raise RuntimeError("limit did not take effect")
    try:
        with mmap.mmap(-1, REQUEST, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS) as pages:
            for offset in range(0, REQUEST, mmap.PAGESIZE):
                pages[offset] = 1
            rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
            return dict(status="allocated", peak_bytes=rss if sys.platform == "darwin" else rss*1024)
    except OSError as exc:
        if exc.errno != errno.ENOMEM:
            raise
        return dict(status="denied")


if __name__ == "__main__":
    if len(sys.argv) == 2 and sys.argv[1] in ("control", "limited"):
        print(json.dumps(probe(sys.argv[1] == "limited")))
    else:
        results = {case: json.loads(subprocess.check_output(
            [sys.executable, "-B", os.path.abspath(__file__), case], timeout=15))
            for case in ("control", "limited")}
        print(json.dumps(results))
        if results["control"]["status"] != "allocated":
            sys.exit("invalid control")
        if results["limited"]["status"] != "denied":
            sys.exit("address-space isolation unverified")
