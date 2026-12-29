"""Recheck the 2026-12-29 mirror and heartbeat evidence without starting a guest."""
import itertools
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[2] / "tools"))
from check_host_loss_evidence import check_recovery, parse_evidence
from offline_sidecar_limits import MODES, ORDERS, check, fields


def load(name):
    return [parse_evidence(line) for line in (HERE / name).read_text().splitlines()]


def verify():
    for name, modes in (("forward.jsonl", MODES), ("reverse.jsonl", MODES[::-1])):
        rows = load(name)
        if tuple(r["mode"] for r in rows) != modes:
            raise ValueError(f"{name} missing or out-of-order mode")
        for r in rows:
            check(r["mode"], r)
            trade = fields(r["trade"])
            if (r["passed"] is not True or r["exits"] != [0, 0, 0] or
                    r["mirror_cpu"] != 17 or r["cpus"] != list(range(10, 18)) or
                    any(int(trade[k + "_in_window"]) != ORDERS for k in ("source", "venue", "report")) or
                    int(trade["drain_ns"]) != 0):
                raise ValueError(f"{name} inconsistent result for {r['mode']}")

    verify_netem(load("netem.jsonl"))


def verify_netem(rows):
    pending = set(itertools.product(range(3), range(2), ("partition", "zero_partition")))
    for r in rows:
        if (any(type(r[k]) is not int for k in ("trial", "target", "venue"))
                or r["venue"] != 1 - r["target"] or r["result"] != "ACK"):
            raise ValueError("inconsistent heartbeat placement or result")
        pending.remove((r["trial"], r["target"], r["case"]))
        check_recovery(r, enforce=False, heartbeat="netem")
    if pending:
        raise ValueError(f"missing cases {pending}")


if __name__ == "__main__":
    verify()
    print("mirror=10 partition=12")
