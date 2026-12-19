"""Verify exact strategy instances for both directions, including every refusal."""
from collections import Counter
import json
from pathlib import Path
import sys

if not __debug__:
    raise RuntimeError("Run without -O")
path = Path(sys.argv[1]) if len(sys.argv)>1 else Path(__file__).with_name("strategy.jsonl")
rows = [json.loads(line) for line in path.read_text().splitlines()]
denied = dict.fromkeys(("no_directory", "no_receipt", "wrong_revision", "wrong_instance",
                        "damaged_receipt", "lost_trade", "no_enumeration", "partial_orders",
                        "partial_trades", "inflight"), "INCOMPLETE")
denied["mislinked"] = "MISMATCH"
expected = [(case, 0) for case in denied] + [("valid", i) for i in range(20)]
assert len(rows) == 2 * len(expected)
first, second = [17, 202, 9], [11, 101, 4]
for direction in (0, 1):
    group = [r for r in rows if r["direction"] == direction]
    assert Counter((r["case"], r["trial"]) for r in group) == Counter(expected)
    for r in group:
        if r["case"] in denied:
            assert r["reason"] == denied[r["case"]]
            assert set(r) == {"direction", "case", "trial", "reason"}
        else:
            assert r["orders"] == {"100000000001": first, "100000000258": second}
            assert r["trades"] == {"T1": first, "T2": second, "T3": first, "T4": second}
            assert r["replayed"] == 4 and r["query_only"] is True and "reason" not in r
print(len(rows), "runs", Counter(r.get("reason", "VERIFIED") for r in rows))
