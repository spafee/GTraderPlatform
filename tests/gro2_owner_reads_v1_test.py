"""Measure the offline owner's complete Ready, Claim and report path."""
import json
from pathlib import Path
import subprocess
import sys


def check_samples(rows, frames, prefix, tip=False, parallel=False):
    if len(rows) != 20:
        raise ValueError(('incomplete', frames, len(rows)))
    for i, row in enumerate(rows):
        generation, position = divmod(i, frames // 2)
        rotating = bool(generation and not position)
        expected = dict(completed_pairs=i+1, rotations_started=generation,
                        rotations_finished=generation,
                        active_segment_frames=frames, packed_history_bytes=prefix,
                        gro2_tiered_checks=0, unresolved=0, gro2_write_measurement_errors=0,
                        gro2_durable_syncs=2, gro2_witness_syncs=2+int(rotating),
                        gro2_archive_compare_bytes=(42+int(parallel) if rotating else 21)*prefix)
        intervals = ('before_ready_ns', 'ready_queue_ns', 'ready_service_ns',
                     'ready_to_claim_ns', 'claim_queue_ns', 'claim_service_ns', 'after_claim_ns')
        spans = [row.get(key) for key in intervals]
        if (any(type(n) is not int or n < 0 for n in spans) or
                sum(spans) != row['completed_ns']-row['started_ns']):
            raise ValueError(('unaccounted time', frames, i, spans))
        if not rotating:
            # Per visit the original archive has 408 B of metadata and
            # each complete generation adds its frames and 480 B of metadata.
            expected['gro2_archive_bytes_read'] = 21*(prefix+408+generation*(frames*404+480))
        if tip:
            expected['gro2_cut_store_bytes_read'] = (99 if rotating else 64 if i == 0 else 62)*120
        if position >= 2:
            # Exclude comparisons across rotation and the first pair after it.
            cuts = 0 if tip else 62*2*120
            expected['gro2_cut_store_bytes_read'] = rows[i-1]['gro2_cut_store_bytes_read']+cuts
            expected['gro2_bytes_read'] = rows[i-1]['gro2_bytes_read']+cuts+21*2*404
        for key, value in expected.items():
            if type(row[key]) is not int or row[key] != value:
                raise ValueError((frames, i+1, key, row[key], value))
        if type(row["gro2_witness_checks"]) is not int or row["gro2_witness_checks"] <= 0:
            raise ValueError(('missing witness', frames, i+1))
    print(frames, prefix, len(rows), 'pairs, rotations', rows[-1]['rotations_finished'])


if __name__ == '__main__':
    exe = Path(sys.argv[1]).resolve(strict=True)
    for frames in (8, 16, 4096):
        trial = subprocess.run([exe, 'owner-loop-soak', '1', '20', str(frames), '256',
                                'packed-varied-witness'], text=True, stdout=subprocess.PIPE,
                               timeout=60)
        if trial.returncode == 77 and frames == 8:
            sys.exit(77)
        trial.check_returncode()
        check_samples([r for r in map(json.loads, trial.stdout.splitlines())
                       if r['type'] == 'sample'], frames, 24994)
    if sys.platform == 'darwin':
        trial = subprocess.run([exe, 'owner-loop-soak', '1', '20', '8', '256',
                                'packed-varied-protected'], text=True, stdout=subprocess.PIPE,
                               timeout=60, check=True)
        check_samples([r for r in map(json.loads, trial.stdout.splitlines())
                       if r['type'] == 'sample'], 8, 24994)
    for frames in (8, 4096):
        trial = subprocess.run([exe, 'owner-loop-soak', '1', '20', str(frames), '256',
                                'packed-varied-tip'], text=True, stdout=subprocess.PIPE,
                               timeout=60, check=True)
        check_samples([r for r in map(json.loads, trial.stdout.splitlines())
                       if r['type'] == 'sample'], frames, 24994, tip=True)
    trial = subprocess.run([exe, 'owner-loop-soak', '1', '20', '8', '256',
                            'packed-varied-tip-phases'], text=True, stdout=subprocess.PIPE,
                           timeout=60, check=True)
    data = list(map(json.loads, trial.stdout.splitlines()))
    pairs = [r for r in data if r['type'] == 'sample']
    phases = [r for r in data if r['type'] == 'storage_intervals']
    check_samples(pairs, 8, 24994, tip=True)
    if len(phases) != len(pairs):
        raise ValueError((len(phases), len(pairs)))
    for row, detail in zip(pairs, phases):
        if row['completed_pairs'] != detail['completed_pairs']:
            raise ValueError(detail)
        for span, key in [('before_ready_ns', 'command'), ('after_claim_ns', 'fill')]:
            if min(detail[key]) < 0 or len(detail[key]) != 4 or sum(detail[key]) != row[span]:
                raise ValueError(detail)
    for frames in (8, 4096):
        trial = subprocess.run([exe, 'owner-loop-soak', '1', '20', str(frames), '256',
                                'packed-varied-readers'], text=True, stdout=subprocess.PIPE,
                               timeout=60, check=True)
        check_samples([r for r in map(json.loads, trial.stdout.splitlines())
                       if r['type'] == 'sample'], frames, 24994, tip=True, parallel=True)
    if sys.platform == 'darwin':
        for mode in ('packed-varied-monitor', 'packed-varied-lease', 'packed-varied-seal-monitor'):
            trial = subprocess.run([exe, 'owner-loop-soak', '1', '20', '8', '256',
                                    mode], text=True, stdout=subprocess.PIPE,
                                   timeout=60, check=True)
            check_samples([r for r in map(json.loads, trial.stdout.splitlines())
                           if r['type'] == 'sample'], 8, 24994, tip=True,
                          parallel=True)
    mode = 'packed-varied-lease-trace' if sys.platform == 'darwin' else 'packed-varied-readers-trace'
    trial = subprocess.run([exe, 'owner-loop-soak', '1', '20', '8', '256', mode],
                           text=True, stdout=subprocess.PIPE, timeout=60, check=True)
    data = list(map(json.loads, trial.stdout.splitlines()))
    pairs = [r for r in data if r['type'] == 'sample']
    trace = [r for r in data if r['type'] == 'storage_trace']
    check_samples(pairs, 8, 24994, tip=True, parallel=True)
    if len(trace) != len(pairs):
        raise ValueError(('trace length',len(trace)))
    for row, entry in zip(pairs,trace):
        if row['completed_pairs'] != entry['completed_pairs']:
            raise ValueError(entry)
        spans = [entry[k] for k in ('command','ready','claim','fill')]
        for wall, cpu, archive, validation in spans:
            if min(wall,cpu,archive,validation)<0 or not wall or validation>wall:
                raise ValueError(entry)
        if (sum(s[2] for s in spans)+entry['outside_bytes'] != row['gro2_archive_bytes_read']
                or entry['outside_bytes'] < 0 or spans[1][0] != row['ready_service_ns']
                or spans[2][0] != row['claim_service_ns']
                or sum(s[3] for s in spans) > row['gro2_archive_validation_ns']):
            raise ValueError((row,entry))
