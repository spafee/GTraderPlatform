"""Validate every placement, including blocked cases, independently of runner status."""
import collections
import itertools
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
from check_host_loss_evidence import EXPECTED, check_recovery, parse_evidence


def verify_dual(path):
    pending = set(itertools.product(itertools.permutations(range(3)), (0, 1)))
    # Neither process can grant authority. There is no recovery timeline.
    numbers = {"old", "standby", "receiver", "prefix", "both_off_ns", "detected_ns", "blocked_ns"}
    times = []
    for line in path.read_text().splitlines():
        r = parse_evidence(line)
        key = ((r["old"], r["standby"], r["receiver"]), r["prefix"])
        if (r.keys() != numbers | {"result", "fresh"} or any(type(r[k]) is not int for k in numbers)
                or r["result"] != "BLOCKED" or r["fresh"] is not None
                or not 0 < r["both_off_ns"] < 300000000 <= r["detected_ns"] <= r["blocked_ns"]):
            raise ValueError(key)
        pending.remove(key)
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
        row = parse_evidence(line)
        case, result = row["case"], row["result"]
        key = (row["old"], row["standby"], row["receiver"], row["trial"], case)
        if any(type(n) is not int for n in key[:-1]):
            raise ValueError(key)
        pending.remove(key)
        outcomes[result] += 1
        if result == "FAILED":
            print(key, row["detail"])
            continue
        if result != expected[case]:
            raise ValueError(key)
        check_recovery(row, enforce=True, heartbeat=None, kill_fault="sender_process_sigkill")
        if not legacy or "observed_us" in row:
            initial = "SYNCED" if row["confirmed_prefix"] else "UNWRITTEN"
            tags = ["LIVE", initial, "LIVE"] + ["PING", "PONG"] * 3 + ["PING", "SUSPECT"]
            events = row["observed_us"]
            previous = 0
            if len(events) != len(tags):
                raise ValueError(key)
            for (tag, at), wanted in zip(events, tags):
                if tag != wanted or type(at) is not int or at < previous:
                    raise ValueError(key)
                previous = at
            # The coordinator starts the timer before PING 4 and stops it
            # after SUSPECT. Subtracting truncated timestamps can add 1 us.
            if events[-1][1] - events[-2][1] > row["detect_us"] + 1:
                raise ValueError(key)
        if result == "ACK":
            times.append(row["fault_to_accept_ns"])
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
