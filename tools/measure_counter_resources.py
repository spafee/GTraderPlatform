"""Sample an offline counter load's temporary files and child peak RSS."""
import argparse
import glob
import json
import os
from pathlib import Path
import resource
import subprocess
import sys
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="new directory for results")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command
    if command[:1] == ["--"]:
        command = command[1:]
    if not command:
        parser.error("missing offline test command")
    args.output.mkdir(parents=True, exist_ok=False)
    pattern = "/tmp/counter-routes-*"
    existing = set(glob.glob(pattern))
    seen = set()
    logical_peak = allocated_peak = samples = 0
    with (args.output / "run.log").open("wb") as log:
        child = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
        while child.poll() is None:
            roots = set(glob.glob(pattern)) - existing
            seen.update(roots)
            if len(seen) > 1:
                # Do not attribute another process's files to this run.
                child.wait()
                raise RuntimeError("multiple new counter directories")
            logical = allocated = 0
            for root in roots:
                for directory, _, names in os.walk(root):
                    for name in names:
                        try:
                            stat = os.stat(os.path.join(directory, name))
                            logical += stat.st_size
                            allocated += stat.st_blocks * 512
                        except FileNotFoundError:
                            pass
            logical_peak = max(logical_peak, logical)
            allocated_peak = max(allocated_peak, allocated)
            samples += 1
            time.sleep(0.25)
    rss = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
    result = dict(exit=child.returncode, samples=samples,
                  max_rss_bytes=rss if sys.platform == "darwin" else rss * 1024,
                  peak_observed_file_bytes=logical_peak,
                  peak_observed_allocated_bytes=allocated_peak,
                  observed_directories=len(seen))
    (args.output / "measure.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))
    if len(seen) != 1:
        print("Expected one new counter directory", file=sys.stderr)
        return 1
    return child.returncode if child.returncode >= 0 else 1


if __name__ == "__main__":
    sys.exit(main())
