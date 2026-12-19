"""Summarize paired eight-event order flows. Keep worker tail outside owner time."""
import csv
import gzip
import math
from pathlib import Path
import sys


def quantiles(values):
    data = sorted(values)
    return [data[math.ceil(len(data) * p / 100) - 1] for p in (50, 95, 99, 100)]


def check(path):
    read = gzip.open if path.suffix == ".gz" else open
    with read(path, "rt", encoding="ascii", newline="") as f:
        rows = [{k: int(v) for k, v in r.items()} for r in csv.DictReader(f)]
    if len(rows) != 1600 or len({r["record_bytes"] for r in rows}) != 1:
        raise ValueError("expected 800 pairs with one record size")
    values = {key: [] for key in ("off", "on", "paired", "after")}
    for i in range(800):
        pair = rows[i * 2:i * 2 + 2]
        for side, r in enumerate(pair):
            enabled = (i % 2) ^ side
            if (r["pair"] != i + 1 or r["record_first"] != i % 2 or
                    r["cancel_first"] != (i // 2) % 2 or r["record"] != enabled or
                    r["attempted"] != 8 * enabled or r["first_loss"] or
                    r["owner_ns"] <= 0 or r["record_bytes"] <= 0 or
                    (r["seal_after_owner_ns"] > 0) != bool(enabled)):
                raise ValueError(f"invalid pair {i + 1}")
        off, on = sorted(pair, key=lambda row: row["record"])
        values["off"].append(off["owner_ns"])
        values["on"].append(on["owner_ns"])
        values["paired"].append(on["owner_ns"] - off["owner_ns"])
        values["after"].append(on["seal_after_owner_ns"])
    print(path.name, "bytes", rows[0]["record_bytes"], "ns p50 p95 p99 max")
    for key, data in values.items():
        print(key, *quantiles(data))


if __name__ == "__main__":
    base = Path(__file__).parent
    for sample in (list(map(Path, sys.argv[1:])) or
                   sorted(base.glob("run*.csv")) + sorted(base.glob("orders*.csv.gz"))):
        check(sample)
