"""Confirm fresh gateway delivery while independent peer owners are active."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import json
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from continuous import analyze
from steady import capture


def run(binary):
    text = subprocess.check_output([binary, "--full"], text=True, timeout=100)
    row = {k: int(v) for k, v in (field.split("=") for field in text.split())}
    duration = row["received_ns"]-row["fault_ns"]
    if (row["prior"] != 65536 or row["next"] != 66438 or duration <= 0
            or duration//1000 != row["kill_to_accept_us"]):
        raise ValueError(row)
    # The shared window counter ends at gateway receipt for this experiment.
    return dict(row, resume_ns=duration, peer_starts=0, peer_completions=0)


if __name__ == "__main__":
    build = Path(sys.argv[1]).resolve(strict=True)
    binary = build / "gtrader_memory_slot_handoff_v1_test"
    solo = [run(binary)["kill_to_accept_us"] for _ in range(3)]
    trials = []
    with TemporaryDirectory() as folder, ThreadPoolExecutor(max_workers=1) as pool:
        begin = time.monotonic()
        workers = pool.submit(capture, build / "gtrader_memory_sidecar_flow_v1_test",
                              Path(folder), False, 36)
        for offset in (4, 14, 24):
            time.sleep(max(0, begin + offset-time.monotonic()))
            trials.append(run(binary))
        result = analyze(workers.result(), trials, "resume_ns")
        print(json.dumps(dict(solo_us=solo, loaded=result)))
