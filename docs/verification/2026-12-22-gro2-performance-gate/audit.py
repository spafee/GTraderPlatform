"""Recount standard G2W6 windows from raw clocks, without the soak library."""
import json
from pathlib import Path
import sys


def audit(directory, trial):
    seconds = trial["duration_seconds"]
    path = directory / f"persistent-soak-{seconds}s-20pps.jsonl"
    with path.open() as stream:
        rows = [r for line in stream if (r := json.loads(line)).get("type") == "sample"]
    limit = seconds * 1000
    ms = 1_000_000
    buckets = [0] * limit
    if len(rows) != seconds * 20:
        raise ValueError("incomplete trial")
    previous = 0
    busy = slow = late = 0
    for i, r in enumerate(rows):
        due, start, finish = r["scheduled_ns"], r["started_ns"], r["completed_ns"]
        if (due != i*50*ms or start < max(previous, due) or finish <= start
                or r["completed_pairs"] != i+1):
            raise ValueError(f"invalid clock at {i+1}")
        if finish < limit*ms:
            buckets[finish//ms] += 1
        busy += finish - start
        slow += finish - start > 50*ms
        late += finish - due > 50*ms
        previous = finish

    # Slide a histogram one millisecond at a time including every empty bucket.
    count = sum(buckets[:1000])
    windows = [count]
    for end in range(1000, limit):
        count += buckets[end] - buckets[end-1000]
        windows.append(count)
    worst = min(windows)
    start = windows.index(worst)
    observed = (sum(buckets), worst, start, sum(w < 20 for w in windows))
    reported = (trial["completed_in_offer_window"], trial["rolling_min_1s"],
                trial["rolling_min_1s_start_ms"], trial["rolling_deficit"]["windows_below_target"])
    if observed != reported:
        raise ValueError((observed, reported))
    backlog = [20*(i+1)-sum(buckets[:(i+1)*1000]) for i in range(29, seconds, 30)]
    print(seconds, observed, "pending every 30s", backlog, "slow", slow, "late", late,
          "processing seconds", busy/1e9, "elapsed seconds", previous/1e9)


if __name__ == "__main__":
    root = Path(sys.argv[1])
    report = json.loads((root / "persistent-soak-report.json").read_text())
    for item in report["trials"]:
        audit(root, item)
