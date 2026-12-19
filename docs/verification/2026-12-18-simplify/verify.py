"""Recompute the paired Linux measurements and verify capacity boundaries."""
import csv
from pathlib import Path
from statistics import median


def measure(host):
    with Path(__file__).with_name(host + ".csv").open(newline="") as f:
        data = list(csv.DictReader(f))
    versions = ("baseline", "candidate")
    seen = {(i, 32769, v) for i in range(1, 6) for v in versions}
    seen |= {(0, c, v) for v in versions for c in (24575, 24576, 32768, 32769)}
    for row in data:
        version = row.pop("version")
        r = {k: int(v) for k, v in row.items()}
        i, c = r["trial"], r["capacity"]
        seen.remove((i, c, version))
        ok = c >= 24576
        expected = (16384, 24576, 0 if ok else 6, 32768 * ok, 24576 * ok,
                    0, 32769 if ok and not i else 0)
        actual = tuple(r[k] for k in ("orders", "minimum", "status", "pending",
                                      "protected", "queued", "verified"))
        if actual != expected or not 0 < r["restore_us"] <= r["ready_us"]:
            raise ValueError((host, version, row))
        if c == 32769:
            if r["new_order_us"] < r["ready_us"]:
                raise ValueError(row)
        elif r["new_order_us"] != -1:
            raise ValueError(row)
        row["version"] = version
    if seen:
        raise ValueError(seen)
    for key in ("peak_rss_kib", "restore_us", "new_order_us"):
        old, new = (median(int(row[key]) for row in data
                           if row["version"] == v and int(row["trial"])) for v in versions)
        print(host, key, old, new, f"{100 * (old - new) / old:.2f}%")


if __name__ == "__main__":
    for name in ("a", "b"):
        measure(name)
