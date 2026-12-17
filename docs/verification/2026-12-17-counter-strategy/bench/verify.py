"""Recompute batch means, pairing the same trial and starting history."""
import csv
import sys
from pathlib import Path
from statistics import median

if not __debug__:
    raise RuntimeError("Run without -O")

root = Path(__file__).resolve().parent
histories = (256, 8192, 14336)
for path in (list(map(Path, sys.argv[1:])) or [root / "linux-a.csv", root / "linux-b.csv"]):
    platform = path.stem
    with path.open() as f:
        rows = list(csv.DictReader(f))
    measured = {}
    for row in rows:
        trial, slot, history = (int(row[k]) for k in ("trial", "slot", "history"))
        name = row["variant"]
        assert 1 <= trial <= 10 and history in histories and slot in (1, 2)
        assert name == ("leased" if (trial+slot) % 2 else "fenced")
        result = [int(row[k]) for k in ("final_orders", "final_facts", "final_position", "final_reserved")]
        assert result == [16384, 32768, 16384, 0]
        assert int(row["pairs"]) == 2048 and int(row["elapsed_ns"]) > 0
        key = trial, history, name
        assert key not in measured
        measured[key] = int(row["elapsed_ns"]) / 2048
    assert len(measured) == 60
    for history in histories:
        def means(name):
            return [measured[i, history, name] for i in range(1, 11)]
        plain, guarded = means("fenced"), means("leased")
        delta = [y-x for x, y in zip(plain, guarded)]
        print(platform, history, "fenced / leased / paired delta (ns)",
              *(round(median(series), 2) for series in (plain, guarded, delta)),
              "positive", sum(x > 0 for x in delta), "of", len(delta))
