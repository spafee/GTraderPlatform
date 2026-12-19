"""Compare complete full and tiered traces against the immediately prior build."""
import argparse
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-18-history-watch"))
import compare as prior

CURRENT = prior.audit.SCOPED_FULL


def validate_reduction(old, new):
    """Both rotations follow a full segment, before the next Ready."""
    for a, b in zip(old, new, strict=True):
        assert (a["rate"], a["seconds"]) == (b["rate"], b["seconds"])
        n = b["rate"] * b["seconds"]
        x, y = a["totals"], b["totals"]
        for key in ("packed_bytes_per_copy", "durable_syncs", "witness_syncs"):
            assert x[key] == y[key]
        for key in ("process_requests", "quorum_transactions"):
            assert x[key] - y[key] == 4 * n
        # The four avoided calls occur after a possible Ready rotation.
        base = y["packed_bytes_per_copy"] + 408
        growth = 4096 * 404 + 480
        saved = 4 * sum(base + (i // 2048) * growth for i in range(n))
        assert x["archive_bytes_read"] - y["archive_bytes_read"] == saved
        assert x["process_read_bytes"] - y["process_read_bytes"] > saved


def analyze(root, version, section):
    data = {}
    if section in ("all", "scale"):
        for size in prior.SIZES:
            data[f"new-{size}"] = prior.capture(root, "full", version, ("new", size))
    if section in ("all", "full"):
        data["full"] = prior.capture(root, "full", version)
    if section in ("all", "tiered"):
        for label in ("gate", "saturated"):
            data[label] = prior.capture(root, label, version)
        for paced, busy in zip(data["gate"], data["saturated"], strict=True):
            paced["diagnostics"] = prior.audit.soak.tiered_diagnostics(
                paced["seconds"], paced["samples"]["completed_ns"], busy["samples"]["completed_ns"])
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path, help="parent of runA and runB for #359")
    parser.add_argument("after", type=Path, help="parent of runA and runB for this revision")
    parser.add_argument("--section", choices=("all", "full", "scale", "tiered"), default="all")
    args = parser.parse_args()
    if not __debug__:
        parser.error("keep assertions enabled")
    results = {}
    for label, folder, revision in (("before", args.before, prior.NEW), ("after", args.after, CURRENT)):
        runs = {h: analyze(folder / f"run{h}", revision, args.section) for h in ("A", "B")}
        assert len({r["binary"] for host in runs.values() for trials in host.values()
                    for r in trials}) == 1
        results[label] = runs
    for host, current in results["after"].items():
        for label, trials in current.items():
            previous = results["before"][host][label]
            if label in ("gate", "saturated"):
                prior.check_work(previous, trials)
            else:
                validate_reduction(previous, trials)
    print(json.dumps(results, separators=(",", ":")))


if __name__ == "__main__":
    main()
