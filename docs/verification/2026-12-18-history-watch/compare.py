"""Recompute complete paired runs. Never fill in an interrupted trial."""
import argparse
from bisect import bisect_left
import json
from pathlib import Path
import sys

PROBE = Path(__file__).resolve().parent.parent / "2026-12-18-ingress-crc"
sys.path.insert(0, str(PROBE))
import audit

NEW = "9f35c0cdc2fc4979eb805cd6d145c513e777ad64"
SIZES = (256, 4096, 32768, 41527)
WORK = ("process_requests", "quorum_transactions", "archive_bytes_read",
        "process_read_bytes", "packed_bytes_per_copy", "durable_syncs", "witness_syncs")


def capture(root, label, version, scale=None):
    """Verify clocks, every raw pair, storage counters and original exit status."""
    name = label if scale is None else f"{scale[0]}-{scale[1]}"
    assert (root / (name + ".status")).is_file(), name
    runs = audit.read_run(root, label, version, scale=scale)
    folder = root / name / "soak"
    report = json.loads((folder / "persistent-soak-report.json").read_text())
    for data, trial in zip(runs, report["trials"], strict=True):
        count = data["seconds"] * data["rate"]
        assert data["totals"]["witness_syncs"] == 2 * count + (count-1) // 2048
        assert trial["process_rss_scope"].startswith("Client-only")
        assert trial["queue_depth_final"] == 0
        data["client_sampled_peak_bytes"] = trial["rss_observed_peak_bytes"]
        data["queue_depth_peak"] = trial["queue_depth_peak"]
        data["producer_schedule_lag_peak_ms"] = trial["producer_schedule_lag_peak_ms"]
    return runs


def check_work(before, after):
    """CPU, wall time and complete background patrols vary with host load."""
    for x, y in zip(before, after, strict=True):
        assert (x["rate"], x["seconds"]) == (y["rate"], y["seconds"])
        for k in WORK:
            assert x["totals"][k] == y["totals"][k], (k, x["totals"][k], y["totals"][k])


def analyze(root, host, section):
    results = {}
    if section in ("all", "scale"):
        for size in SIZES:
            before = capture(root, "full", audit.REVISION, ("old", size))
            after = capture(root, "full", NEW, ("new", size))
            check_work(before, after)
            results[f"old-{size}"], results[f"new-{size}"] = before, after
    prior = json.loads((PROBE / f"samples-{host}.json").read_text())
    if section in ("all", "full"):
        results["full"] = capture(root, "full", NEW)
        check_work(prior["full"], results["full"])
    if section in ("all", "tiered"):
        for label in ("gate", "saturated"):
            results[label] = capture(root, label, NEW)
            check_work(prior[label], results[label])
        for paced, busy in zip(results["gate"], results["saturated"], strict=True):
            offered = paced["samples"]["completed_ns"]
            loaded = busy["samples"]["completed_ns"]
            diag = audit.soak.tiered_diagnostics(paced["seconds"], offered, loaded)
            # Include the busy tail only for the independent capacity estimate.
            if busy["stats"]["longest_overdue"] == len(loaded) - 1:
                ms = [t // 1_000_000 for t in loaded]
                assert diag["capacity_min_1s"] == min(
                    bisect_left(ms, t+1000) - bisect_left(ms, t) for t in range(ms[-1]-999))
            else:
                assert diag["capacity_min_1s"] is None
            assert diag["response_p99_ns"] == paced["stats"]["quantiles_ns"]["schedule_to_finish"][1]
            assert diag["outstanding_at_deadline"] == len(offered) - paced["stats"]["completed_in_offer_window"]
            paced["diagnostics"] = diag
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("A", type=Path)
    parser.add_argument("B", type=Path)
    parser.add_argument("--section", choices=("all", "scale", "full", "tiered"), default="all")
    args = parser.parse_args()
    if not __debug__:
        parser.error("keep assertions enabled")
    data = {h: analyze(getattr(args, h), h, args.section) for h in ("A", "B")}
    for version in (NEW, audit.REVISION):
        builds = {r["binary"] for host in data.values() for pair in host.values()
                  for r in pair if r["revision"] == version}
        assert len(builds) == (1 if version == NEW or args.section in ("all", "scale") else 0)
    print(json.dumps(data, separators=(",", ":")))


if __name__ == "__main__":
    main()
