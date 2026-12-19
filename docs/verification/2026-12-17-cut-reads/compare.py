"""Validate the Linux comparison without pooling unlike durations or machines."""
import csv
from pathlib import Path
import json
from statistics import median

from verify import ROOT, REVISION, check_counts, checks

CONTROL = 'a6c00d9275474b999ca30bfd89fd8dd99f9ad0f4'


def order(i):
    names = ('control', 'finalcopy')
    return names if i % 2 else names[::-1]


def capture(raw):
    data = {}
    for n in range(1, 5):
        for mode in order(n):
            label = f'pair-{n}-{mode}'
            folder = raw / label / 'soak'
            rev = CONTROL if mode == 'control' else REVISION
            sha = (raw / (label + '.sha256')).read_text().split()[0]
            report = json.loads((folder / 'persistent-soak-report.json').read_text())
            assert all(not t['working_tree_status'] for t in report['trials'])
            trials = checks.from_raw(folder, rev, sha, 41527, [5, 15], prefix_revision=rev)
            data[label] = dict(revision=rev, binary_sha256=sha, history=41527, trials=trials)
    return data


def validate(data):
    assert len(data) == 8
    for mode, rev in [('control', CONTROL), ('finalcopy', REVISION)]:
        records = [data[f'pair-{i}-{mode}'] for i in range(1, 5)]
        assert len({r['binary_sha256'] for r in records}) == 1
        for r in records:
            assert r['revision'] == rev and r['history'] == 41527
            assert [t['seconds'] for t in r['trials']] == [5, 15]
            for t in r['trials']:
                check_counts(t, mode == 'finalcopy')
                assert checks.windows(t['elapsed_ms'], t['seconds']) == t['gate']
        for i in (0, 1):
            ts = [r['trials'][i] for r in records]
            print(mode, ts[0]['seconds'], 'p50/p99/p99.9 ms',
                  [round(median(t['service_ns'][q] for t in ts)/1e6, 4) for q in range(3)],
                  'rolling minimum', [t['gate']['rolling_min_1s'] for t in ts],
                  'short windows', [t['gate']['low'] for t in ts])
            print('  service p50 ms', [round(t['service_ns'][0]/1e6, 3) for t in ts])
            print('  service p99 ms', [round(t['service_ns'][1]/1e6, 3) for t in ts])
            print('  process CPU/roundtrip/quorum ms per pair',
                  [round(median(t['totals'][name] / len(t['elapsed_ms']) for t in ts)/1e6, 4)
                   for name in ('process_cpu_ns', 'process_roundtrip_ns', 'quorum_ns')])


def queue_cost():
    with (ROOT / 'watcher.csv').open() as stream:
        rows = list(csv.DictReader(stream))
    assert len(rows) == 12
    for i, row in enumerate(rows):
        assert int(row['trial']) == i//2 + 1 and row['observations'] == '200'
        assert row['mode'] == ('fresh' if (i//2+i%2)%2 == 0 else 'reuse')
        assert 0 < float(row['median_us']) <= float(row['p99_us']) <= float(row['max_us'])
    for mode in ('fresh', 'reuse'):
        print(mode, 'median of medians/p99/mean us',
              [median(float(x[k]) for x in rows if x['mode'] == mode)
               for k in ('median_us', 'p99_us', 'mean_us')])


if __name__ == '__main__':
    import argparse
    if not __debug__:
        raise RuntimeError('Run with assertions enabled')
    p = argparse.ArgumentParser()
    p.add_argument('raw', nargs='?', type=Path)
    p.add_argument('--capture', action='store_true')
    args = p.parse_args()
    if args.capture:
        if not args.raw:
            p.error('expected a raw run directory')
        print(checks.format_samples(capture(args.raw)))
    else:
        data = json.loads((ROOT / 'comparison.json').read_text())
        if args.raw:
            assert capture(args.raw) == data
        validate(data)
        queue_cost()
