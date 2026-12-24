#!/usr/bin/env python3
"""Run the Linux 24-hour offline test with bounded memory and a single summary."""

import argparse
import json
import os
from pathlib import Path
import resource
import subprocess
import tempfile
import time


def cgroup_headroom(pid, root=Path("/sys/fs/cgroup"), proc=Path("/proc")):
    """Minimum visible hard-limit margin, in MiB. None means no finite limit."""
    groups = (proc / str(pid) / "cgroup").read_text().splitlines()
    for line in groups:
        _, controllers, group = line.split(":", 2)
        if "memory" in controllers.split(","):
            root = root / "memory"
            limit, usage = "memory.limit_in_bytes", "memory.usage_in_bytes"
            break
    else:
        group = next((line[3:] for line in groups if line.startswith("0::")), "")
        limit, usage = "memory.max", "memory.current"
    if not group.startswith("/") or ".." in Path(group).parts:
        raise ValueError("unresolved memory cgroup")
    path = root / group.lstrip("/")
    margins = []
    while True:
        if path == root and limit == "memory.max" and not (path / limit).exists():
            break
        bound = (path / limit).read_text().strip()
        if bound != "max" and int(bound) < 1 << 60:
            margins.append((int(bound) - int((path / usage).read_text())) // (1 << 20))
        if path == root:
            break
        path = path.parent
    return min(margins, default=None)


def memory():
    fields = {}
    for line in Path("/proc/meminfo").read_text().splitlines():
        key, value = line.split(":", 1)
        if key in ("MemTotal", "MemAvailable", "MemFree"):
            fields[key] = int(value.split()[0]) // 1024
    return fields


def run(binary, config, summary):
    # The operator also checks the effective cgroup limits before launch.
    initial = memory()
    if initial["MemTotal"] < 16384 or initial["MemAvailable"] < 12288 or initial["MemFree"] < 5120:
        raise RuntimeError("insufficient physical memory")
    start = time.monotonic()
    report = {"start_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
              "state": "starting", "minimum_available_mib": initial["MemAvailable"]}
    with summary.open("x") as out:
        json.dump(report, out)

    def publish():
        report["elapsed_seconds"] = int(time.monotonic() - start)
        with tempfile.NamedTemporaryFile(mode="w", dir=summary.parent, delete=False) as out:
            json.dump(report, out, sort_keys=True)
        os.replace(out.name, summary)

    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    resource.setrlimit(resource.RLIMIT_AS, (4 << 30, 4 << 30))
    os.nice(10)
    with tempfile.TemporaryDirectory(dir=summary.parent) as work, tempfile.TemporaryFile() as metrics:
        child = subprocess.Popen([binary, "--daily-soak", config], cwd=work,
                                 stdout=metrics, stderr=subprocess.STDOUT)
        report.update(state="running", pid=child.pid)
        last = -60
        try:
            while child.poll() is None:
                current = memory()
                available = current["MemAvailable"]
                report["minimum_available_mib"] = min(available, report["minimum_available_mib"])
                elapsed = time.monotonic() - start
                reasons = [name for name, triggered in (
                    ("low_available", available < 8192),
                    ("low_free", current["MemFree"] < 3072),
                    ("timeout", elapsed > 87120)) if triggered]
                if reasons or elapsed - last >= 60:
                    report.update(available_mib=available, free_mib=current["MemFree"])
                    try:
                        report["cgroup_margin_mib"] = cgroup_headroom(child.pid)
                    except (OSError, ValueError):
                        report["cgroup_margin_mib"] = "unavailable"
                    if reasons:
                        report.update(state="guard_stop", guard_reasons=reasons,
                                      guard_available_mib=available, guard_free_mib=current["MemFree"],
                                      guard_elapsed_seconds=int(elapsed))
                    # pread leaves the child writer's offset untouched.
                    data = os.pread(metrics.fileno(), 16384, 0).decode(errors="replace")
                    for line in data.split("\n")[:-1]:
                        if line.startswith("completed="):
                            report.update({k: int(v) for k, v in
                                           (field.split("=") for field in line.split())})
                    publish()
                    if reasons:
                        break
                    last = elapsed
                time.sleep(1)
        finally:
            if child.poll() is None:
                child.kill()
            report["returncode"] = child.wait()
            report["peak_kib"] = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
            if report["state"] == "running":
                report["state"] = "failed" if child.returncode else "verifying"
            publish()
        if report["state"] != "verifying":
            return 1
        metrics.seek(0)
        for field in metrics.read().decode().split():
            key, value = field.split("=")
            report[key] = int(value)
    if (report["elapsed_seconds"] < 86400 or report.get("count") != 200000 or
            report.get("completed") != 200000 or report.get("pending") != 400000 or
            report.get("reopened") != 1 or report.get("position") != 199999 or
            report.get("working") != 1):
        report["state"] = "failed"
        publish()
        return 1
    report["state"] = "passed"
    publish()
    return 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("config", type=Path)
    parser.add_argument("summary", type=Path)
    args = parser.parse_args()
    raise SystemExit(run(args.binary.resolve(strict=True), args.config.resolve(strict=True),
                         args.summary.absolute()))
