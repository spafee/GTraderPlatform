"""Offline A-to-B tail analysis. The observer never controls order release."""
import argparse
from collections import Counter
from pathlib import Path
import os
import subprocess
import sys
import tempfile
import time

MS = 1_000_000


def timeline(lines):
    clock = None
    expected = None
    events = []
    for line in lines:
        if line.startswith('stage=AB '):
            if expected is not None:
                raise ValueError('duplicate AB summary')
            expected = dict(field.split('=') for field in line.split())
        if line.startswith('queue_clock '):
            if clock is not None:
                raise ValueError('duplicate clock')
            clock = tuple(map(int, line.split()[1:]))
        if line.startswith('queue_tail '):
            i, a, b, d, prior_b, prior_d, ready = map(int, line.split()[1:])
            if not (0 <= i < 200000 and 0 <= a <= b <= d and
                    0 <= prior_b <= prior_d <= ready <= b and b-a >= MS):
                raise ValueError('inconsistent queue boundaries')
            if events and (i <= events[-1][0] or a < events[-1][1] or prior_b < events[-1][2]):
                raise ValueError('out-of-order tail')
            events.append((i, a, b, d, prior_b, prior_d, ready))
    if clock is None or expected is None or int(expected['n']) != 200000:
        raise ValueError('missing 200000-order trace')
    start, release, copied, catchup = clock
    if start <= 0 or ((release, copied, catchup) != (0, 0, 0) and
                      not (0 < release <= copied and catchup > 0)):
        raise ValueError('inconsistent archive times')
    peak = int(expected['max_ns'])
    if int(expected['over_1ms']) != len(events) or (events and max(b-a for _,a,b,*_ in events) != peak) or (
            not events and peak >= MS):
        raise ValueError('incomplete queue tail')
    return clock, events


def split(event):
    # Left-to-right partition of [A, B]. Report completion is the last
    # recorded point before polling, not proof of a thread wake-up.
    _, a, b, _, prior_b, prior_d, ready = event
    x, y, z = max(a, prior_b), max(a, prior_d), max(a, ready)
    return x-a, y-x, z-y, b-z


def summarize(clock, events, samples):
    start, release, copied, catchup = clock
    counts = Counter()
    bursts = 0
    last = -2
    for event in events:
        i, a, b, *_ = event
        bursts += int(last+1 != i)
        last = i
        pieces = split(event)
        if sum(pieces) != b-a:
            raise ValueError('missing duration')
        counts['after_ready_ge_ms'] += int(pieces[3] >= MS)
        counts['before_ready_ge_ms'] += int(sum(pieces[:3]) >= MS)
        if release:
            counts['overlap_copy'] += int(a < copied and b > release)
            counts['overlap_catchup'] += int(a < release+catchup and b > release)
            counts['before_release'] += int(b <= release)
            counts['after_both'] += int(a >= max(copied, release+catchup))
    print('queue_summary', 'tails', len(events), 'consecutive_runs', bursts, dict(counts))
    print('queue_archive_ns', release, copied, release+catchup)
    print('owner_sched_samples', len(samples), 'monotonic_start_ns', start)
    # Show the largest independent post-completion gaps as well as the
    # largest total delay. Scheduler intervals are context, not causality.
    top = sorted(events, key=lambda e: split(e)[3], reverse=True)[:8]
    if events:
        maxima = [max(events, key=lambda e: e[2]-e[1])]
        for part in range(3):
            maxima.append(max(events, key=lambda e: split(e)[part]))
        for event in maxima:
            if event not in top:
                top.append(event)
    for event in top:
        i, a, b, *_ = event
        parts = split(event)
        overlaps = [(left-start, right-start, wait) for left,right,wait in samples
                    if parts[3] and left < start+b and right > start+b-parts[3]]
        print('queue_detail_ns', i, a, b, 'backlog prior_order prior_report post_ready',
              *parts, 'max_overlapping_wait_sample', max(overlaps, key=lambda v: v[2], default=None))


def observe(program, mode):
    with tempfile.TemporaryFile(mode='w+') as log:
        launched = time.monotonic_ns()
        samples = []
        previous = None
        with subprocess.Popen([program, mode], stdout=log,
                              env=dict(os.environ, GTRADER_QUEUE_TIMELINE='1')) as child:
            stats = Path(f'/proc/{child.pid}/task/{child.pid}/schedstat')
            while child.poll() is None:
                left = time.monotonic_ns()
                try:
                    wait = int(stats.read_text().split()[1])
                except (OSError, IndexError, ValueError):
                    previous = None
                else:
                    if previous and wait >= previous[1]:
                        samples.append((previous[0], time.monotonic_ns(), wait-previous[1]))
                    previous = left, wait
                time.sleep(.002)
        ended = time.monotonic_ns()
        log.seek(0)
        for line in log:
            if not line.startswith('queue_tail '):
                print(line, end='')
        log.seek(0)
        try:
            clock, events = timeline(log)
            if not (launched <= clock[0] <= ended):
                raise ValueError('incompatible monotonic clocks')
            summarize(clock, events, samples)
        finally:
            if child.returncode:
                raise SystemExit(child.returncode)


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('binary')
    cli.add_argument('mode', choices=['multi', 'lag'])
    args = cli.parse_args()
    if not sys.platform.startswith('linux'):
        cli.error('scheduler observation requires Linux')
    observe(args.binary, '--'+args.mode+'-capacity')
