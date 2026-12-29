"""Offline checks for complete VM matrices. No fallback to a subset."""
import itertools
from pathlib import Path
import statistics
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tools"))
from check_host_loss_evidence import check_observations, check_recovery, parse_evidence


def check(path, kind):
    if kind not in ("single", "controller", "replicated"):
        raise ValueError(kind)
    remaining = set(itertools.permutations(range(3)))
    times = []
    for line in path.read_text().splitlines():
        r = parse_evidence(line)
        role = ((r["old"], r["standby"], r["receiver"]) if kind == "single"
                else (r["issuer"], r["receiver"], r["replacement"]))
        if any(type(i) is not int for i in role) or role not in remaining:
            raise ValueError((kind, role))
        remaining.remove(role)
        ns = r["fault_to_accept_ns"]
        if type(ns) is not int or not 0 < ns <= 10_000_000_000:
            raise ValueError((kind, role))
        if kind == "single":
            if r["case"] != "loss" or r["result"] != "ACK":
                raise ValueError((kind, role))
            # The VM archive has a first-acceptance bound. Its ACK is diagnostic.
            check_recovery(r, enforce=False, heartbeat=None, kill_fault="guest_off")
            check_observations(r)
            if not r["off_us"]:
                raise ValueError((kind, role))
        else:
            check_double(r, kind)
        times.append(ns/1e6)
    if remaining:
        raise ValueError(remaining)
    print(kind, len(times), "RTO ms min/median/max", min(times), statistics.median(times), max(times))


def check_double(r, kind):
    # The original controller-only run cannot establish survivor readback.
    flags = {"missing_record_blocked"}
    if kind == "replicated":
        flags.update({"survivor_readback", "changed_fill_blocked"})
    numbers = {"both_off_ns", "fenced_ns", "verified_ns", "retained", "verified",
               "final_position", "final_hold"}
    if (r.keys() != numbers | flags | {"issuer", "receiver", "replacement", "fault_to_accept_ns", "terms"}
            or any(type(r[k]) is not int for k in numbers) or any(r[k] is not True for k in flags)
            or r["terms"] != [1, 2, 3] or any(type(t) is not int for t in r["terms"])
            or not 0 < r["both_off_ns"] <= r["fenced_ns"] <= r["fault_to_accept_ns"] <= r["verified_ns"]
            or (r["retained"], r["verified"], r["final_position"], r["final_hold"]) != (4, 8, 8, 0)):
        raise ValueError(f"inconsistent two-guest evidence: {kind}")


if __name__ == "__main__":
    root = Path(sys.argv[1]) if len(sys.argv) == 2 else Path(__file__).parent
    for case in ("single", "controller", "replicated"):
        check(root / (case + ".jsonl"), case)
