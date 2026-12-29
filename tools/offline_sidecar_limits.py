#!/usr/bin/env python3
"""Offline Linux guest experiment. No storage ACK, live endpoint or trading rights.

Run with Python 3.12+, ip, tc, a delegated cgroup v2 parent with cpu + io,
and dedicated scratch block storage. Only the **child** cgroup is configured.
Each round uses a fresh network namespace, exclusively over its own loopback.
"""
import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time


MODES = ("baseline", "cpu", "disk", "network", "joint")
ORDERS = 20_000
FACTS = ORDERS * 7 // 2
BYTES = FACTS * 23 * 8
QUOTA = "25000 100000"
WRITE_RATE = 1 << 20


def fields(text):
    result = {}
    for word in text.split():
        name, sep, value = word.partition("=")
        if sep:
            if name in result:
                raise ValueError(f"duplicate {name}")
            result[name] = value
    return result


def device_fields(text, device):
    rows = [line for line in text.splitlines() if line.split()[:1] == [device]]
    if len(rows) != 1:
        raise ValueError(f"expected a single row for {device}")
    return fields(rows[0])


def check(mode, row):
    """Reject missing evidence, inactive limits, partial streams or simulated timing."""
    live = fields(row["trade"])
    expected = dict(mirror_cpu=row["mirror_cpu"], slots=ORDERS, orders=ORDERS,
                    count=FACTS, facts=FACTS, pending=FACTS, depth=32, failure=0,
                    reserved=3 * ORDERS // 4, position=5 * ORDERS // 4,
                    confirmed_residual=3 * ORDERS // 4, reconciled=ORDERS,
                    remaining=0, cold_reserved=0)
    if mode not in MODES or "functional_only" in live or "mirror_failed_batch" in live:
        raise ValueError("invalid mode, scheduled clock or failed mirror")
    for key, value in expected.items():
        if live.get(key) != str(value):
            raise ValueError(f"unexpected {key}")
    for key in ("source_in_window", "venue_in_window", "report_in_window"):
        if not 0 <= int(live.get(key, "-1")) <= ORDERS:
            raise ValueError(f"invalid {key}")
    if int(live.get("drain_ns", "-1")) < 0 or int(live.get("cold_ns", "-1")) < 0:
        raise ValueError("missing drain or cold reconciliation")
    if row["sink"].strip() != f"verified={FACTS} bytes={BYTES}":
        raise ValueError("mirror readback failed")

    seconds = row["seconds"]
    if mode in ("cpu", "joint"):
        usage = re.search(r"^usage_usec (\d+)$", row["cpu_stat"], re.M)
        if not usage or not 0 < int(usage[1]) <= 250_000 * seconds + 100_000:
            raise ValueError("CPU consumption outside budget")
        throttled = re.search(r"^nr_throttled (\d+)$", row["cpu_stat"], re.M)
        if row["cpu_max"].strip() != QUOTA or not throttled or not int(throttled[1]):
            raise ValueError("no CPU throttling in the new group")
    elif row["cpu_max"].split()[:1] != ["max"]:
        raise ValueError("unexpected CPU limit in control group")
    if mode in ("disk", "joint"):
        limit = device_fields(row["io_max"], row["device"])
        stat = device_fields(row["io_stat"], row["device"])
        if (limit.get("wbps") != str(WRITE_RATE) or int(stat.get("wbytes", "0")) < BYTES
                or seconds < BYTES / WRITE_RATE - 0.5):
            raise ValueError("write limit or accounting missing on the scratch device")
    elif row["io_max"].strip():
        raise ValueError("unexpected I/O limit in control group")
    if mode in ("network", "joint"):
        stats = re.search(r"Sent (\d+) bytes .*?\(dropped (\d+), overlimits (\d+)", row["qdisc"])
        rate = re.search(r"\brate (8Mbit|8000Kbit|8000000bit)\b", row["qdisc"])
        if (not row["qdisc"].startswith("qdisc tbf ") or not rate or not stats or int(stats[1]) < BYTES
                or int(stats[2]) or not int(stats[3]) or seconds < BYTES / 1_000_000 - 0.5):
            raise ValueError("missing loopback shaping or unexpected drops")
    elif "qdisc tbf " in row["qdisc"]:
        raise ValueError("unexpected loopback shaping in control group")


def isolate_network():
    before = os.stat("/proc/self/ns/net").st_ino
    os.unshare(os.CLONE_NEWNET)
    if os.stat("/proc/self/ns/net").st_ino == before:
        raise RuntimeError("expected a new network namespace")
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True, timeout=5)


def bind(cpus, group=None):
    """Called before exec in a single-threaded supervisor, never in the owner."""
    os.sched_setaffinity(0, cpus)
    if group:
        membership = group / "cgroup.procs"
        membership.write_text(str(os.getpid()))
        if str(os.getpid()) not in membership.read_text().split():
            raise RuntimeError("cgroup migration failed")
    # Moving into the cgroup can itself restrict the requested cpuset.
    if os.sched_getaffinity(0) != cpus:
        raise RuntimeError("unexpected CPU affinity")


def stop(child):
    if child.poll() is None:
        child.kill()
    child.wait(timeout=5)


def run_stream(args, group, work, cpus, row):
    # The worker, TCP relay and disk sink share the quota. Only the mirror
    # export thread in the trading process moves off the trading CPU set.
    mirror = {row["mirror_cpu"]}

    def sidecar():
        bind(mirror, group)

    config = work / "system.conf"
    config.write_text(f"daily_order_slots={ORDERS}\n")
    with ExitStack() as stack:
        def spawn(command, **kwargs):
            child = stack.enter_context(subprocess.Popen(command, cwd=work, **kwargs))
            stack.callback(stop, child)
            return child

        listener = stack.enter_context(socket.socket())
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(5)
        client = stack.enter_context(socket.create_connection(listener.getsockname(), 5))
        client.settimeout(None)
        server = stack.enter_context(listener.accept()[0])
        server.settimeout(None)
        start = time.monotonic()
        pressure = None
        if row["mode"] in ("cpu", "joint"):
            pressure = spawn([sys.executable, "-c",
                              "import time\nend=time.monotonic()+100\nwhile time.monotonic()<end: pass"],
                             preexec_fn=sidecar)
        sink = spawn([args.sink, str(ORDERS), "mixed"], stdin=server, stderr=subprocess.PIPE,
                     preexec_fn=sidecar)
        server.close()
        trade = spawn([args.trade, "--daily-mixed32-mirror", config],
                      env=dict(os.environ, GTRADER_TEST_MIRROR_CPU=str(row["mirror_cpu"])),
                      preexec_fn=lambda: bind(cpus - mirror),
                      stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        relay = spawn(["cat"], stdin=trade.stdout, stdout=client, preexec_fn=sidecar)
        client.close()
        trade.stdout.close()
        deadline = time.monotonic() + 90
        for child in (trade, relay, sink):
            child.wait(timeout=max(0, deadline - time.monotonic()))
        row.update(seconds=time.monotonic() - start,
                   trade=trade.stderr.read().decode(), sink=sink.stderr.read().decode(),
                   exits=[child.returncode for child in (trade, relay, sink)])
        if any(row["exits"]) or (pressure is not None and pressure.poll() is not None):
            raise ValueError("unexpected child exit")


def run_case(args, mode, row):
    isolate_network()
    if mode in ("network", "joint"):
        subprocess.run(["tc", "qdisc", "add", "dev", "lo", "root", "tbf", "rate", "8mbit",
                        "burst", "128kb", "latency", "500ms"], check=True, timeout=5)
    cpus = os.sched_getaffinity(0)
    if len(cpus) < 4:
        raise ValueError("need at least four CPUs")
    dev = args.scratch.stat().st_dev
    if not os.major(dev) or dev == Path("/").stat().st_dev:
        raise ValueError("need a dedicated scratch block device")
    row.update(device=f"{os.major(dev)}:{os.minor(dev)}", cpus=sorted(cpus), mirror_cpu=max(cpus))
    if not Path("/sys/dev/block", row["device"]).exists():
        raise ValueError("scratch filesystem has no block device")
    group = args.parent / f"mirror-{os.getpid()}-{mode}"
    group.mkdir()
    try:
        if mode in ("cpu", "joint"):
            (group / "cpu.max").write_text(QUOTA)
        if mode in ("disk", "joint"):
            (group / "io.max").write_text(f"{row['device']} wbps={WRITE_RATE}")
        with tempfile.TemporaryDirectory(dir=args.scratch) as work:
            run_stream(args, group, Path(work), cpus, row)
        for key in ("cpu.max", "cpu.stat", "io.max", "io.stat"):
            row[key.replace(".", "_")] = (group / key).read_text()
        row["qdisc"] = subprocess.check_output(
            ["tc", "-s", "qdisc", "show", "dev", "lo"], text=True, timeout=5)
        check(mode, row)
    finally:
        group.rmdir()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("trade", "sink", "scratch", "parent"):
        parser.add_argument(name, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--reverse", action="store_true")
    args = parser.parse_args()
    if sys.platform != "linux" or not hasattr(os, "unshare"):
        parser.error("Linux with Python 3.12+ required")
    if not {"cpu", "io"} <= set((args.parent / "cgroup.subtree_control").read_text().split()):
        parser.error("cpu and io controllers must already be delegated")
    failed = False
    for mode in reversed(MODES) if args.reverse else MODES:
        row = dict(mode=mode, passed=False)
        start = time.monotonic()
        try:
            run_case(args, mode, row)
            row["passed"] = True
        except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as error:
            row["error"] = str(error)
            failed = True
        row["round_seconds"] = time.monotonic() - start
        print(json.dumps(row), flush=True)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
