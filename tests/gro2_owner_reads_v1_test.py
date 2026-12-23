"""Measure the offline owner's complete Ready, Claim and report path."""
import json
from pathlib import Path
import subprocess
import sys


def check_samples(rows, frames, prefix):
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
                        gro2_archive_compare_bytes=(42 if rotating else 21)*prefix)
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
        if position >= 2:
            # Exclude comparisons across rotation and the first pair after it.
            cuts = 62*2*120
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
