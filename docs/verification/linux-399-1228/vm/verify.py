"""Offline checks for complete VM matrices. No fallback to a subset."""
import itertools
import json
from pathlib import Path
import statistics
import sys


def check(path, kind):
    remaining = set(itertools.permutations(range(3)))
    times = []
    for line in path.read_text().splitlines():
        r = json.loads(line)
        ns = r["fault_to_accept_ns"]
        if kind == "single":
            role = (r["old"], r["standby"], r["receiver"])
            valid = (r["case"] == "loss" and r["fault"] == "guest_off" and r["result"] == "ACK"
                     and 0 < r["off_us"] <= r["detect_us"] and r["detect_us"] >= 300000
                     and r["confirmed_prefix"] == 1 and r["reconstructed_from_receiver"] == 3
                     and r["new_facts"] == 4 and r["final_hold"] == 0
                     and r["fresh"] == "100000000325" and sum(r["phase_ns"].values()) == ns
                     and r["rto_ns"] >= ns)
        else:
            role = (r["issuer"], r["receiver"], r["replacement"])
            valid = (0 < r["both_off_ns"] <= r["fenced_ns"] <= ns <= r["verified_ns"]
                     and r["terms"] == [1, 2, 3] and r["retained"] == 4
                     and r["final_position"] == 8 and r["final_hold"] == 0
                     and r["missing_record_blocked"] is True)
            if kind == "replicated":
                valid = valid and r["survivor_readback"] is True and r["changed_fill_blocked"] is True
        remaining.remove(role)
        if not valid or r["verified"] != 8 or not 0 < ns <= 10_000_000_000:
            raise ValueError((kind, role))
        times.append(ns/1e6)
    if remaining:
        raise ValueError(remaining)
    print(kind, len(times), "RTO ms min/median/max", min(times), statistics.median(times), max(times))


if __name__ == "__main__":
    root = Path(sys.argv[1]) if len(sys.argv) == 2 else Path(__file__).parent
    for case in ("single", "controller", "replicated"):
        check(root / (case + ".jsonl"), case)
