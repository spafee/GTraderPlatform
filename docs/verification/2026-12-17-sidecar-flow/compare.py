from pathlib import Path
import argparse
import csv
import gzip
import hashlib
import json
import subprocess
import sys


MODES = ('normal', 'paused', 'resuming')


def collect(build):
    flow = build / 'gtrader_memory_sidecar_flow_v1_test'
    peak = build / 'gtrader_counter_recovery_v1_test'
    digest = lambda p: hashlib.sha256(p.read_bytes()).hexdigest()
    hashes = {p.name: digest(p) for p in (flow, peak)}
    runs, generations = [], []
    for i in range(3):
        for j in range(3):
            mode = MODES[(i + j) % 3]
            for receiver in (('poll', 'wake') if i % 2 == 0 else ('wake', 'poll')):
                first = (i + MODES.index(mode) + (receiver == 'wake')) % 2 == 0
                for limit in ((1, 32) if first else (32, 1)):
                    rows = subprocess.check_output(
                        [flow, '--benchmark', mode, str(limit), receiver],
                        text=True, timeout=180).splitlines()
                    assert rows[1].startswith(f'{mode},{limit},{receiver},')
                    runs.append(rows)
        generations.append(subprocess.check_output(
            [peak, '--generation-peak'], text=True, timeout=60).splitlines())
    assert hashes == {p.name: digest(p) for p in (flow, peak)}
    return dict(sha256=hashes, runs=runs, generations=generations)


def summarize(data):
    assert len(data['runs']) == 36 and len(data['generations']) == 3
    writer = csv.writer(sys.stdout, lineterminator='\n')
    cases = set()
    for number, rows in enumerate(data['runs']):
        meta = next(csv.DictReader(rows[:2]))
        mode, receiver = meta.pop('mode'), meta.pop('receiver')
        assert receiver in ('poll', 'wake')
        values = {key: int(val) for key, val in meta.items()}
        limit = values['limit']
        prior, width = values['prior'], values['samples']
        assert mode in MODES and limit in (1, 32) and (prior, width) == (14336, 2048)
        cases.add((number // 12, mode, receiver, limit))
        assert values['verified_facts'] == 32768
        assert (32768 + limit - 1) // limit <= values['syncs'] <= 32768
        assert values['backlog_before_drain'] == dict(normal=0, paused=1, resuming=28672)[mode]
        start, end = values['delivered_start'], values['delivered_end']
        assert start == dict(normal=28672, paused=28671, resuming=24576)[mode]
        assert start <= end <= 32768 and (mode != 'paused' or end == start)
        values['ack_progress'] = end - start
        assert values['release_to_receive_ns'] >= values['release_to_handoff_ns']
        for key in ('reject_high_ns', 'reject_above_low_ns', 'release_to_handoff_ns', 'release_to_receive_ns'):
            assert (values[key] > 0) == (mode == 'resuming')
        samples = list(csv.DictReader(rows[2:]))
        assert [int(s['quote']) for s in samples] == list(range(prior + 1, prior + width + 1))
        assert all(sum(int(s[k + '_ns']) for k in ('route', 'venue', 'apply')) <=
                   int(s['roundtrip_ns']) + 2 for s in samples)
        assert values['burst_ns'] >= sum(int(s['roundtrip_ns']) for s in samples)
        values['first_roundtrip_ns'] = int(samples[0]['roundtrip_ns'])
        values['orders_per_second'] = round(1e9 * width / values['burst_ns'])
        for field in ('route', 'venue', 'apply', 'roundtrip'):
            ordered = sorted(int(s[field + '_ns']) for s in samples)
            for name, rank in [('p50', 500), ('p99', 990), ('p999', 999), ('max', 1000)]:
                values[field + '_' + name + '_ns'] = ordered[(width * rank + 999) // 1000 - 1]
        if not number:
            writer.writerow(['run', 'mode', 'receiver', *values])
        writer.writerow([number + 1, mode, receiver, *values.values()])
    assert len(cases) == 36
    for trial in data['generations']:
        assert len(trial) == 3
        for i, line in enumerate(trial):
            row = {k: int(v) for k, v in (p.split('=') for p in line.split())}
            assert row['generation'] == i + 1 and row['live_pairs'] == (1, 2, 2)[i]
            assert row['slots_per_owner'] == 16384 and row['query_orders'] == 2 + i
            assert row['query_trades'] == (3, 4, 4)[i] and row['process_peak_rss_bytes'] > 0
            assert 0 < row['setup_restore_us'] <= row['setup_to_receive_us']


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit("Run with assertions enabled")
    parser = argparse.ArgumentParser()
    parser.add_argument('archive', type=Path)
    parser.add_argument('--build', type=Path, help='Collect new samples in a new archive')
    args = parser.parse_args()
    if args.build:
        result = collect(args.build.resolve())
        with args.archive.open('xb') as output:
            output.write(gzip.compress(json.dumps(result).encode(), mtime=0))
    summarize(json.loads(gzip.decompress(args.archive.read_bytes())))
