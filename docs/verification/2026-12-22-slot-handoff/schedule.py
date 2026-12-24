"""Sample the Linux offline parked pipeline on the .4 test CPU layout."""
import os
from pathlib import Path
import resource
import subprocess
import sys
import tempfile
import time


def memory():
    mem = {r.split()[0]: int(r.split()[1]) for r in Path('/proc/meminfo').read_text().splitlines()}
    vm = dict(r.split() for r in Path('/proc/vmstat').read_text().splitlines())
    return mem['MemAvailable:']//1024, mem['MemFree:']//1024, int(vm['pswpin']), int(vm['pswpout'])


def require(ok, detail):
    if not ok:
        raise RuntimeError(detail)


def sample(p, mode, initial, start, timeout=160):
    tasks = Path(f'/proc/{p.pid}/task')
    roles = {'owner': p.pid}
    while len(roles) < 4:
        require(p.poll() is None and time.monotonic()-start < 6, 'startup failed')
        for t in tasks.iterdir():
            name = (t/'comm').read_text().strip()
            if name in ('gro2-source', 'gro2-receiver', 'gro2-generator'):
                roles[name[5:]] = int(t.name)
        time.sleep(.001)
    for role, tid in roles.items():
        mask = {26, 27, 28, 29}
        if role == 'source':
            mask = {26, 27} if mode == 'alternate' else {32, 33}
        elif mode in ('local', 'alternate'):
            mask = {28, 29, 30, 31}
        elif mode == 'split' and role != 'generator':
            mask = {26, 27} if role == 'owner' else {28, 29}
        os.sched_setaffinity(tid, mask)
        require(os.sched_getaffinity(tid) == mask, role)
    previous = {}
    observed = {}
    while p.poll() is None:
        now = time.monotonic()-start
        available, free, reads, writes = memory()
        require(available >= 16384 and free >= 3500 and reads-initial[2] < 8192
                and writes-initial[3] < 512 and now < timeout, 'resource guard')
        for role, tid in roles.items():
            try:
                fields = (tasks/str(tid)/'schedstat').read_text().split()
            except (FileNotFoundError, ProcessLookupError):
                continue
            wait = int(fields[1])
            delta = wait-previous.get(role, wait)
            previous[role] = wait
            sampled = time.monotonic_ns()
            if delta >= 1000000:
                print('delay', role, round(now, 6), delta, observed[role], sampled)
            observed[role] = sampled
        time.sleep(.02)
    print('wait_ns', previous)
    require(len(previous) == 4 and p.returncode == 0, 'incomplete sample')


def run(binary, mode):
    profile, _, layout = mode.partition(':')
    if layout:
        require(profile in ('cycle', 'peak'), profile)
    else:
        layout, profile = mode, 'default'
    require(layout in ('shared', 'split', 'local', 'alternate'), mode)
    initial = memory()
    print('start', mode, initial, flush=True)
    # Shorter history for equal-count peak and 11-minute mixed runs.
    slots = 240000 if profile == 'default' else 160000
    option = '--daily-mixed32-cycle' if profile == 'cycle' else '--daily-mixed32-sleep'
    require(initial[0] > 24576 and initial[1] > (5400 if slots == 240000 else 4900), 'insufficient headroom')
    with tempfile.TemporaryDirectory(dir='.') as td:
        config = Path(td)/'slots'
        config.write_text(f'daily_order_slots = {slots}\n')
        begin = time.monotonic()
        before = os.times()
        with subprocess.Popen(['taskset', '-c', '26-29', binary,
                               option, str(config)]) as p:
            try:
                sample(p, layout, initial, begin, 800 if profile == "cycle" else 160)
            finally:
                if p.poll() is None:
                    p.kill()
    after = os.times()
    cost = (after.children_user-before.children_user +
            after.children_system-before.children_system)
    print('done', mode, memory(), round(cost, 3), flush=True)


if __name__ == '__main__':
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    resource.setrlimit(resource.RLIMIT_AS, (3 << 30, 3 << 30))
    require(len(sys.argv) > 2, 'usage: schedule.py BINARY [cycle:|peak:]shared|split|local|alternate ...')
    for spec in sys.argv[2:]:
        run(sys.argv[1], spec)
