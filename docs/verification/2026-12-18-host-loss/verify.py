"""Recompute the host-loss acceptance table from the complete two-way run."""
import json
from pathlib import Path


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def main():
    rows = [json.loads(line) for line in Path(__file__).with_name("samples.jsonl").read_text().splitlines()]
    negatives = {"rollback": "BLOCKED", "corrupt": "BLOCKED", "no_proof": "NO_PROOF"}
    expected = {(d, i, case) for d in range(2) for i in range(20) for case in ("partition", "loss")}
    expected |= {(d, 0, case) for d in range(2) for case in negatives}
    for r in rows:
        key = (r["direction"], r["trial"], r["case"])
        require(key in expected, key)
        expected.remove(key)
        require(r["detect_us"] >= 300000 and r["confirmed_prefix"] == 1, r)
        loss = r["case"] == "loss"
        require(r["fault"] == ("guest_off" if loss else "partition"), r)
        if r["case"] in negatives:
            require(r["result"] == negatives[r["case"]] and r["fresh"] is None, r)
            require(not {"grant_us", "accepted_us", "rto_ns"}.intersection(r), r)
            continue
        if loss:
            require(0 < r["off_us"] <= r["detect_us"], r)
        else:
            require((r["old_submit"], r["old_cancel_order"], r["old_cancel_request"]) == (904, 903, 91), r)
        require(r["result"] == "ACK" and r["fresh"] == "100000000325", r)
        require(r["stale_rejected"] == (0 if loss else 2), r)
        require((r["recovered"], r["new_facts"], r["verified"]) == (3, 4, 8), r)
        require((r["late_hold"], r["final_hold"]) == (4, 0), r)
        require(r["detect_us"] <= r["grant_us"] <= r["accepted_us"] <= r["durable_us"]
                <= r["rto_ns"] // 1000 <= r["protected_us"], r)
        require(r["rto_ns"] <= 10_000_000_000, r)
    require(not expected, expected)
    print("direction case n max_detect_ms max_accept_ms p50_ms p95_ms max_rto_ms max_protect_ms")
    for direction in range(2):
        for case in ("loss", "partition"):
            group = [r for r in rows if r["direction"] == direction and r["case"] == case]
            times = sorted(r["rto_ns"] / 1e6 for r in group)
            values = (max(r["detect_us"] for r in group) / 1000,
                      max(r["accepted_us"] for r in group) / 1000,
                      times[9], times[18], times[-1], max(r["protected_us"] for r in group) / 1000)
            print(direction, case, len(group), *(f"{v:.3f}" for v in values))
    print("verified", sum(r.get("verified", 0) for r in rows),
          "stale_rejected", sum(r.get("stale_rejected", 0) for r in rows),
          "max_off_us", max(r.get("off_us", 0) for r in rows))


if __name__ == "__main__":
    main()
