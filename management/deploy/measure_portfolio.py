"""Sample one new private Linux manager.test process group only."""
import csv
import os
from pathlib import Path
import subprocess
import sys
import time


def sample(leader):
    rss = workers = 0
    for entry in Path("/proc").glob("[0-9]*/stat"):
        try:
            fields = entry.read_text().rsplit(")", 1)[1].split()
            if int(fields[2]) == leader and int(fields[3]) == leader:
                workers += 1
                rss += int(fields[21]) * os.sysconf("SC_PAGE_SIZE")
        except (OSError, UnicodeError, IndexError, ValueError):
            continue
    return workers, rss


def measure(path):
    if not Path("/proc/self/stat").exists():
        raise SystemExit("requires Linux procfs")
    if os.environ.get("MANAGER_PORTFOLIO_LOAD") not in {str(i) for i in range(1, 13)}:
        raise SystemExit("explicit offline account count required")
    os.umask(0o077)
    with open(path, "x", newline="") as out:
        stats = csv.writer(out)
        stats.writerow(["elapsed_ms", "processes", "sum_rss_bytes", "tmp_used_delta_bytes"])
        start = time.monotonic()
        free = os.statvfs("/tmp")
        peak = disk = 0
        proc = subprocess.Popen(
            ["./manager.test", "-test.run=^TestPortfolioLoad$", "-test.v",
             "-test.count=1", "-test.timeout=40m"], start_new_session=True)
        while proc.poll() is None:
            count, rss = sample(proc.pid)
            used = (free.f_bavail - os.statvfs("/tmp").f_bavail) * free.f_frsize
            peak, disk = max(peak, rss), max(disk, used)
            stats.writerow([int((time.monotonic() - start) * 1000), count, rss, used])
            out.flush()
            time.sleep(1)
        print("peak_sum_rss_bytes", peak, "peak_tmp_used_delta_bytes", disk)
        return proc.returncode


if __name__ == "__main__":
    sys.exit(measure(sys.argv[1]))
