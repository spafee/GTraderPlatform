"""Recheck the 2026-12-29 mirror and heartbeat evidence without starting a guest."""
import itertools
import json
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[2] / "tools"))
from offline_sidecar_limits import MODES, ORDERS, check, fields


def load(name):
    return [json.loads(line) for line in (HERE / name).read_text().splitlines()]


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

    pending = set(itertools.product(range(3), range(2), ("partition", "zero_partition")))
    for r in load("netem.jsonl"):
        pending.remove((r["trial"], r["target"], r["case"]))
        prefix = int(r["case"] == "partition")
        expected = dict(result="ACK", venue=1-r["target"], fault="heartbeat_netem",
                        heartbeat_link="netem", dropped_ping=4, reconnected_pong=5,
                        stale_rejected=2, verified=8, new_facts=4, late_hold=4, final_hold=0,
                        local_at_start=prefix, confirmed_prefix=prefix, recovered=4-prefix,
                        reconstructed_from_receiver=4-prefix)
        for key, value in expected.items():
            if type(r[key]) is not type(value) or r[key] != value:
                raise ValueError(f"inconsistent heartbeat evidence for {key}")
        phases = r["phase_ns"]
        if not (0 < r["drop_observed_ns"] < 300_000_000 <= phases["detection"] and
                300_000 <= r["detect_us"] == phases["detection"] // 1000 and
                sum(phases.values()) == r["fault_to_accept_ns"] <= r["rto_ns"]):
            raise ValueError("inconsistent takeover timing")
    if pending:
        raise ValueError(f"missing cases {pending}")


if __name__ == "__main__":
    verify()
    print("mirror=10 partition=12")
