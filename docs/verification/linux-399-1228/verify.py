"""Validate every placement, including blocked cases, independently of runner status."""
import collections
import itertools
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
from check_host_loss_evidence import EXPECTED


def verify_dual(path):
    pending = set(itertools.product(itertools.permutations(range(3)), (0, 1)))
    times = []
    for line in path.read_text().splitlines():
        r = json.loads(line)
        key = ((r["old"], r["standby"], r["receiver"]), r["prefix"])
        pending.remove(key)
        if (r["result"] != "BLOCKED" or r["fresh"] is not None
                or not 0 < r["both_off_ns"] < 300000000 <= r["detected_ns"] <= r["blocked_ns"]):
            raise ValueError(key)
        times.append(r["blocked_ns"])
    if pending:
        raise ValueError(pending)
    print(path.name, len(times), "blocked by ms", max(times)/1e6)


def verify(path, rounds, legacy=False):
    expected = EXPECTED if legacy else dict(EXPECTED, loss_corrupt="BLOCKED")
    if rounds <= 0:
        raise ValueError("positive rounds required")
    pending = {(a, b, c, t, case)
               for a, b, c in itertools.permutations(range(3))
               for t in range(rounds)
               for case in (expected if not t else ("partition", "loss", "zero_partition"))}
    outcomes = collections.Counter()
    times = []
    for line in path.read_text().splitlines():
        row = json.loads(line)
        case, result = row["case"], row["result"]
        key = (row["old"], row["standby"], row["receiver"], row["trial"], case)
        pending.remove(key)
        outcomes[result] += 1
        if result == "FAILED":
            print(key, row["detail"])
            continue
        if result != expected[case] or row["detect_us"] < 300000:
            raise ValueError(key)
        if not legacy:
            tags = [event[0] for event in row["observed_us"]]
            if tags[-8:] != ["PING", "PONG"] * 3 + ["PING", "SUSPECT"]:
                raise ValueError(key)
            killed = case in {"loss", "fresh_disk", "zero_prefix", "zero_loss_no_proof", "loss_corrupt"}
            if row["fault"] != ("sender_process_sigkill" if killed else "partition"):
                raise ValueError(key)
            if killed and not 0 <= row["off_us"] <= row["detect_us"]:
                raise ValueError(key)
            if case == "loss_corrupt" and (row["held"], row["facts"], row["reason"]) != (4, 4, "PREFIX"):
                raise ValueError(key)
        if result != "ACK":
            if row["fresh"] is not None or "fault_to_accept_ns" in row or "rto_ns" in row:
                raise ValueError(key)
            continue
        ns = row["fault_to_accept_ns"]
        phases = row["phase_ns"]
        if (not 0 < ns <= row["rto_ns"] <= 10**10
                or sum(phases.values()) != ns or min(phases.values()) < 0
                or set(phases) != {"detection", "revoke", "query", "rebuild_and_reconcile",
                                   "grant", "first_accept"}
                or row["confirmed_prefix"] != int(not case.startswith("zero_"))
                or row["confirmed_prefix"] + row["reconstructed_from_receiver"] != 4
                or row["new_facts"] != 4
                or row["fresh"] != "100000000325" or row["verified"] != 8
                or row["final_hold"] != 0 or row["late_hold"] != 4
                or row["stale_rejected"] != (2 if "partition" in case else 0)):
            raise ValueError(key)
        times.append(ns)
    if pending:
        raise ValueError(pending)
    print(path.name, outcomes, "first accept ms", min(times)/1e6, max(times)/1e6)
    if outcomes["FAILED"]:
        sys.exit(1)


if __name__ == "__main__":
    if sys.argv[2] == "dual":
        verify_dual(Path(sys.argv[1]))
    else:
        verify(Path(sys.argv[1]), int(sys.argv[2]), sys.argv[3:] == ["--legacy"])
