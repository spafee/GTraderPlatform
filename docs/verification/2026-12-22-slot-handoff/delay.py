"""Positive control for the queue: interrupt only the writer before a real data sync."""
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from continuous import check


def probe(build):
    binary = build / "gtrader_memory_sidecar_flow_v1_test"
    for mode in ("normal", "pause", "pause", "normal")*2:
        with TemporaryDirectory() as tmp:
            path = Path(tmp)/"pulse.csv"
            with path.open("w") as out:
                subprocess.run([binary, "--pressure", mode, "4095", "20000"],
                               check=True, stdout=out, stderr=subprocess.PIPE, timeout=60)
            r = check(path, mode, 4095, 20000, 48000)
            if r["rejected"] or r["verified_facts"] != 96000:
                raise ValueError("storage delayed trading admission")
            keys = ("mode", "rejected", "max_pending", "max_age_ns", "verified_facts")
            row = {k:r[k] for k in keys}
            if mode == "pause":
                rec = r["recovery"]
                if (rec["event_attempts"] == 0 or rec["max_pending"] <= r["high"] or
                        rec["event_accepted_per_s"] != rec["event_attempts_per_s"]):
                    raise ValueError(rec)
                duration = r["pause_end_ns"]-r["pause_begin_ns"]
                row.update(pause_ns=duration,
                           during=rec["event_attempts"], admitted=round(rec["event_accepted_per_s"]*duration/1e9),
                           catchup=rec["status"], to_low_ns=rec.get("to_low_ns"))
            yield row


if __name__ == "__main__":
    print(json.dumps(list(probe(Path(sys.argv[1]).resolve(strict=True)))))
