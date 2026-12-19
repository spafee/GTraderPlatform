"""Extract numerical columns and independently check the original reports."""
import csv
import gzip
import hashlib
import io
import json
from pathlib import Path
import sys

from compare import COLUMNS, check, metrics


def extract_trial(folder, index, history, pairs):
    report = json.loads((folder / "persistent-soak-report.json").read_text())
    trial = report["trials"][index]
    seconds = trial["duration_seconds"]
    name = f"{folder.name}-{seconds}"
    check(report["require_on_time"] and report["require_rolling_pps"] == 20
          and trial["initial_history_pairs"] == history
          and trial["history_format"] == "packed-varied-witness"
          and trial["active_segment_frames"] == 4096
          and trial["offered_rate_pairs_per_second"] == 20
          and not trial["working_tree_status"], name)
    samples = (folder / Path(trial["raw_samples"]).name).read_bytes()
    rows = []
    for line in samples.splitlines():
        row = json.loads(line)
        if row["type"] == "sample":
            rows.append(row)
            pairs.writerow([name] + [row[k] for k in COLUMNS])
    data = metrics(rows, seconds)
    check(data["on_time"] == trial["completed_in_offer_window"] and
          data["minimum"] == trial["rolling_min_1s"] and
          data["deficient"] == trial["rolling_deficit"]["windows_below_target"]
          and (not data["deficient"] or data["worst_start_ms"] ==
               trial["rolling_deficit"]["worst_window"]["start_ms"])
          and data["calls"] == trial["gro2_pread_calls_total"] and
          data["p50"] == trial["route_service_pair_p50_ns"] and
          data["p99"] == trial["route_service_pair_p99_ns"] and
          data["p999"] == trial["route_service_pair_p99_9_ns"], name)
    times = {}
    for line in (folder / "console").read_text().splitlines():
        fields = line.split()
        if len(fields) == 2 and fields[0] in ("user", "sys"):
            times[fields[0]] = fields[1]
    return dict(run=name, **data, peak_rss=trial["rss_observed_peak_bytes"],
                batch_user_s=times["user"], batch_sys_s=times["sys"],
                batch_exit=int((folder / "result").read_text()),
                commit=trial["source_revision"], binary=trial["binary_sha256"],
                raw_sha256=hashlib.sha256(samples).hexdigest())


def extract(source, dest):
    dest.mkdir(exist_ok=True)
    results = []
    with (dest / "pairs.csv.gz").open("wb") as raw, gzip.GzipFile(
            fileobj=raw, mode="wb", filename="", mtime=0) as zipped, io.TextIOWrapper(
            zipped, newline="") as f:
        pairs = csv.writer(f, lineterminator="\n")
        pairs.writerow(["run"] + COLUMNS)
        for prefix, histories in (("small", [256,4096,32768,41527]), ("full", [41527])):
            for n in (1,2):
                for history in histories:
                    for index in range(2):
                        for side in "ABC":
                            folder = source / f"{prefix}{n}-{history}-{side}"
                            results.append(extract_trial(folder, index, history, pairs))
    with (dest / "results.csv").open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(results[0]), lineterminator="\n")
        writer.writeheader()
        writer.writerows(results)


if __name__ == "__main__":
    extract(Path(sys.argv[1]), Path(sys.argv[2]))
