"""Matched steady series, identical drivers, optional issuer faults at 155 seconds."""
from concurrent.futures import ThreadPoolExecutor
import csv
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from managers import overlap
from steady import analyze, capture


def collect(build, folder, faults, reverse=False):
    folder.mkdir()
    samples = []

    def save(runs):
        (folder/"runs").write_text(json.dumps(samples))

    with (folder/"host").open("w") as stream, ThreadPoolExecutor(max_workers=1) as pool:
        monitor = subprocess.Popen(["iostat", "-w", "1", "disk0"], stdout=stream)
        try:
            (folder/"before").write_bytes(subprocess.check_output(["vm_stat"]))
            peers = pool.submit(capture, build/"gtrader_memory_sidecar_flow_v1_test",
                                folder, False, 96 if reverse else 306, lead=1.90 if reverse else 0.90, on_captured=save, telemetry=samples)
            if faults:
                time.sleep(16 if reverse else 155)
                data = subprocess.check_output([build/"gtrader_memory_generation_v1_test",
                                                "--managers"], timeout=120)
                (folder/"events").write_bytes(data)
            peers.result()
            (folder/"after").write_bytes(subprocess.check_output(["vm_stat"]))
        finally:
            monitor.terminate()
            monitor.wait()


def plateau(path):
    # Longest interval with the very same observed delivered count.
    # End it at the last matching observation, never at the next batch.
    best = (0, 0, 0, 0)
    previous = None
    with path.open() as stream:
        reader = csv.reader(stream)
        for _ in range(3):
            next(reader)
        for r in reader:
            done = int(r[3])
            if previous != r[5]:
                previous = r[5]
                start = done
                refused = first = 0
            if r[7] == "0":
                if not refused:
                    first = done-start
                refused += 1
            if done-start > best[0]:
                best = done-start, first, refused, int(r[6])
    return dict(flat_ns=best[0], first_ns=best[1], rejected=best[2], pending=best[3])


def report(folder, reverse=False):
    samples = json.loads((folder/"runs").read_text())
    runs = [(folder/f"{i}.csv", s["pressure_start_ns"]) for i,s in enumerate(samples)]
    metrics = analyze(runs, diagnostics=True)
    if metrics["max_release_error_ns"] > 100_000_000 or metrics["seconds"] != (90 if reverse else 300):
        raise ValueError("invalid pressure schedule")
    for sample, expected in zip(samples, metrics.pop("by_owner")):
        if sum(v for k,v in sample.items() if k.startswith("reject_")) != expected:
            raise ValueError("phase counts disagree")
    metrics.update({key:sum(s[key] for s in samples) for key in samples[0]
                    if key.startswith(("slow_", "reject_"))})
    # Select on elapsed sync, independent of the number of refusals.
    worst = sorted(range(len(samples)), key=lambda i:samples[i]["max_sync"], reverse=True)[:3]
    metrics["slowest"] = [dict(owner=i, sync_ns=samples[i]["max_sync"],
                               **plateau(runs[i][0])) for i in worst]
    def counters(name):
        lines = (folder/name).read_text().splitlines()[1:]
        return {k:int(v.strip().rstrip(".")) for k,v in (r.split(":") for r in lines)}
    before, after = counters("before"), counters("after")
    metrics["vm_delta"] = {k:after[k]-before[k] for k in ("Swapins", "Swapouts", "Pageouts")}
    events = folder/"events"
    if events.exists() and not reverse:
        metrics.update(overlap(runs, events.read_text()))
    elif events.exists():
        rows = [{k:int(v) for k,v in (item.split("=") for item in line.split())}
                for line in events.read_text().splitlines()]
        origin = runs[0][1]+3*10**9
        if len(rows)!=30 or any(not origin<=r["begin"]<r["end"]<origin+90*10**9
                                or r["round"]!=i or r["revision"]!=1+2*(i+1)+(i+1)//2
                                for i,r in enumerate(rows)):
            raise ValueError("fault coverage")
    return metrics


if __name__ == "__main__":
    build = Path(sys.argv[1]).resolve(strict=True)
    reverse = "--reverse" in sys.argv[2:]
    with TemporaryDirectory() as tmp:
        directories = [Path(tmp)/name for name in ("control", "fault")]
        if reverse:
            directories.reverse()
        invalid = {}
        for directory in directories:
            try:
                collect(build, directory, directory.name=="fault", reverse)
            except ValueError as exc:
                if not (directory/"runs").exists():
                    raise
                invalid[directory] = str(exc)
        for directory in directories:
            if directory in invalid:
                print(directory.name, "EXCLUDED", invalid[directory], flush=True)
            else:
                print(directory.name, json.dumps(report(directory, reverse)), flush=True)
        if not reverse:
            from window import inspect
            for directory in directories:
                print(directory.name, "secondary 90 s", json.dumps(inspect(directory)), flush=True)
        if invalid:
            raise SystemExit("unmatched primary series")
