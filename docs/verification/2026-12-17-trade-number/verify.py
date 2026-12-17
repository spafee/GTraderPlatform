"""Recompute the scope and results of the offline decimal-key experiment."""
import csv
import json
from pathlib import Path
from statistics import median

ROOT = Path(__file__).resolve().parent


def handoffs(name, repeats):
    decimal = name == "decimal"
    cases = {"filled", "cancelled", "denied"}
    rejected = {"missing", "substitution", "unfenced", "lost_trade", "cash",
                "stale", "pending", "no_denial", "delayed"}
    items = [json.loads(row) for row in (ROOT / (name + ".jsonl")).read_text().splitlines()]
    assert len(items) == 2 * (len(cases) * repeats + len(rejected))
    for direction in range(2):
        rows = [r for r in items if r["direction"] == direction]
        keys = [(r["trial"], r["case"]) for r in rows]
        assert len(keys) == len(set(keys))
        assert set(keys) == ({(i, c) for i in range(repeats) for c in cases} |
                             {(0, c) for c in rejected})
        good = []
        for r in rows:
            t, c = r["trial"], r["case"]
            assert r.get("trade_id_rule") == ("Decimal9To16" if decimal else None)
            assert r["issued"] == (1 if c == "missing" else 2)
            assert r["executions"] == (2 if c in {"cancelled", "pending"} else 3)
            first_lots = 1 if c in {"cancelled", "pending"} else 4
            assert r["position"] == first_lots + 1 + t % 3
            assert r["held"] == (6 if c == "pending" else 3 - t % 3)
            if c in rejected:
                reason = {"cash": "MISMATCH", "delayed": "OLD_BOOK"}.get(c, "INCOMPLETE")
                assert r["reason"] == reason and "fresh" not in r and "ack_us" not in r
                continue
            assert r["fresh"] == "100000000260" and r["reopened"] is True
            assert r["facts"] == (8 if c == "filled" else 9)
            assert r["final"] == r["position"] + 4
            expected = "000000128" if c == "cancelled" else "9999999999999999"
            assert r["trade_id"] == (expected if decimal else "T" + str(r["executions"] + 1))
            assert 0 < r["stopped_us"] <= r["fresh_us"] <= r["ack_us"]
            good.append(r)
        print(name, direction, len(good), "successful,", len(rejected), "isolated",
              "median/max us", [(median(r[k] for r in good), max(r[k] for r in good))
                                for k in ("fresh_us", "ack_us")])


def allocations(host):
    with (ROOT / (host + ".csv")).open(newline="") as f:
        rows = list(csv.DictReader(f))
    modes = ("explicit", "decimal")
    assert len(rows) == 60
    pos = 0
    for trial in range(1, 7):
        for count in (2, 64, 1024, 8192, 16384):
            for mode in (modes if trial % 2 else modes[::-1]):
                row = rows[pos]
                pos += 1
                assert row["variant"] == mode and int(row["orders"]) == count
                assert int(row["trial"]) == trial
                assert all(int(row[k]) == count // 2 for k in ("trades", "position", "working"))
                assert int(row["mappings"]) == (count // 2 if mode == "explicit" else 0)
                assert int(row["restore_us"]) >= 0
            old, new = sorted(rows[pos-2:pos], key=lambda r: r["variant"], reverse=True)
            assert old["authority_size"] == new["authority_size"]
            assert int(new["issuer_alloc_bytes"]) == 0
            assert int(old["issuer_alloc_bytes"]) > 0
            assert int(old["restore_alloc_bytes"]) - int(new["restore_alloc_bytes"]) == int(old["issuer_alloc_bytes"])
    for mode in modes:
        group = [r for r in rows if r["orders"] == "16384" and r["variant"] == mode]
        print(host, mode, "medians", *(median(int(r[k]) for r in group)
              for k in ("issuer_alloc_bytes", "restore_alloc_bytes", "restore_us")))


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Enable assertions for verification")
    handoffs("decimal", 20)
    handoffs("legacy", 2)
    for system in ("linux-a", "linux-b"):
        allocations(system)
