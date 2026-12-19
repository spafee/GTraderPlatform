"""Verify the complete sets of offline handoffs, including blocked cases."""
from collections import Counter
import json
from pathlib import Path


if not __debug__:
    raise RuntimeError("Run without -O")
root = Path(__file__).resolve().parent


def read(name, cases, rounds, blocked):
    rows = [json.loads(line) for line in (root / name).read_text().splitlines()]
    expected = [(case, i) for case in cases for i in range(rounds)]
    expected.extend((case, 0) for case in blocked)
    assert len(rows) == 2 * len(expected)
    for direction in (0, 1):
        group = [r for r in rows if r["direction"] == direction]
        assert Counter((r["case"], r["trial"]) for r in group) == Counter(expected)
    return rows


denied = dict(cash="MISMATCH", missing="INCOMPLETE", changed="REQUERY", lost_grant="UNKNOWN")
live = read("dual.jsonl", ("before", "queued", "after", "late"), 20, denied)
for row in live:
    case = row["case"]
    late = int(case == "late")
    assert (row["old_submit"], row["old_cancel_order"], row["old_cancel_request"]) == (904, 903, 91)
    assert (row["last_quote"], row["quote_barrier"], row["fenced"]) == (5, 105, 2)
    assert row["issued"] == 2 - (case == "missing")
    assert row["position"] == 4 + late and row["held"] == 4 - late
    if case in denied:
        assert row["result"] == denied[case] and row["fresh"] is row["new_order"] is None
        assert not row.keys() & {"trade_id", "reopened", "new_quote"}
        assert row["final"] == row["facts"] == 4 + (case == "changed")
        assert row["reserved"] == 4 - (case == "changed")
    else:
        assert row["result"] == "ACK" and row["reopened"] is True
        assert (row["new_quote"], row["new_order"], row["fresh"]) == (6, 907, "100000000325")
        assert row["trade_id"] == ("T3" if late else "T2")
        assert row["facts"] == 6 + late and row["final"] == 8 + late and row["reserved"] == 4 - late
print("live", len(live), "fenced", sum(r["fenced"] for r in live), Counter(r["result"] for r in live))

reasons = dict.fromkeys(("missing", "substitution", "unfenced", "lost_trade",
                         "stale", "pending", "no_denial"), "INCOMPLETE")
reasons.update(cash="MISMATCH", delayed="OLD_BOOK")
cold = read("cold.jsonl", ("filled", "cancelled", "denied"), 5, reasons)
for row in cold:
    case = row["case"]
    partial = case in ("cancelled", "pending")
    late = 1 + row["trial"] % 3
    assert row["issued"] == 2 - (case == "missing")
    assert row["executions"] == (2 if partial else 3)
    assert row["position"] == late + (1 if partial else 4)
    assert row["held"] == 4 - late + (3 if case == "pending" else 0)
    assert row["stopped_us"] > 0
    if case in reasons:
        assert row["reason"] == reasons[case]
        assert not row.keys() & {"fresh", "trade_id", "reopened", "facts", "final", "fresh_us", "ack_us"}
    else:
        assert row["fresh"] == "100000000260" and "reason" not in row
        assert row["reopened"] is True and row["trade_id"] == ("T3" if partial else "T4")
        assert row["facts"] == (8 if case == "filled" else 9)
        assert row["final"] == row["position"] + 4
        assert row["stopped_us"] < row["fresh_us"] < row["ack_us"]
print("cold", len(cold), Counter(r.get("reason", "ACK") for r in cold))
print("reopened", sum(r.get("reopened", False) for r in live + cold))
