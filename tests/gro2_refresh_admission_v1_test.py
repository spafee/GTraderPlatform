"""Hold a real trading window while a separate baseline coordinator tries refresh."""
from contextlib import contextmanager
import json
import subprocess
import sys
import time


@contextmanager
def run(args):
    process = subprocess.Popen(args, stdout=subprocess.PIPE, stdin=subprocess.PIPE)
    try:
        yield process
    finally:
        if process.poll() is None:
            process.kill()
        process.wait()
        process.stdout.close()
        process.stdin.close()


def check(rows, reserved=False):
    if len(rows) != 100:
        raise ValueError(('incomplete', len(rows)))
    for i, row in enumerate(rows):
        generation, pos = divmod(i, 16)
        rotating = generation > 0 and pos == 0
        checks = 17 if reserved else 21
        expected = {
            'completed_pairs': i+1, 'rotations_finished': generation,
            'active_segment_frames': 32, 'packed_history_bytes': 3987010,
            'gro2_durable_syncs': 2, 'gro2_witness_syncs': (4 if reserved else 2)+int(rotating),
            'gro2_tiered_checks': 0, 'gro2_write_measurement_errors': 0,
            'gro2_archive_compare_bytes': ((42 if reserved else 43) if rotating else checks)*3987010,
            'unresolved': 0,
        }
        if reserved:
            expected.update(gro2_quorum_transactions=28 if rotating else 20+2*(i == 0),
                            gro2_process_requests=21 if rotating else 16+2*(i == 0),
                            gro2_prepare_calls=2+int(rotating), gro2_commit_calls=int(rotating))
        if not rotating:
            expected['gro2_archive_bytes_read'] = checks*(3987010+408+generation*(32*404+480))
        for name,value in expected.items():
            if row[name] != value:
                raise ValueError((i,name,row[name],value))


def check_worker_trace(rows, traces):
    if len(rows) != len(traces) or not rows:
        raise ValueError('missing worker traces')
    fields = ('gro2_process_requests', 'gro2_process_service_ns', 'gro2_observe_ns',
              'gro2_prepare_ns', 'gro2_commit_ns', 'gro2_observe_calls')
    for row, trace in zip(rows, traces):
        if row['completed_pairs'] != trace['completed_pairs']:
            raise ValueError('wrong pair')
        lanes = [trace[name+'_worker'] for name in ('command', 'ready', 'claim', 'fill', 'outside')]
        for lane in lanes:
            if len(lane) != len(fields) or any(type(n) is not int or n < 0 for n in lane):
                raise ValueError('malformed worker timing')
            if sum(lane[2:5]) > lane[1]:
                raise ValueError('quorum time exceeds service')
        for i, key in enumerate(fields):
            if sum(lane[i] for lane in lanes) != row[key]:
                raise ValueError(('unaccounted work', key))
        if not lanes[1][3] or not lanes[2][3] or any(lanes[i][3] for i in (0, 3, 4)):
            raise ValueError('unexpected reservation boundary')
        if bool(lanes[1][4]) != bool(row['manifest_commits']) or any(lanes[i][4] for i in (0, 2, 3, 4)):
            raise ValueError('unexpected rotation boundary')


def exercise(baseline, owner, *quorum):
    if len(quorum) not in (0, 2):
        raise ValueError("expected both loopback port and cluster ID")
    mode = 'packed-varied-reserved-window' if quorum else 'packed-varied-window'
    with run([baseline, '--admission']) as refresh:
        if refresh.stdout.readline() != b'prepared\n':
            raise RuntimeError('baseline setup failed')
        with run([owner, 'owner-loop-soak','5','20','32','41527',mode,*quorum]) as worker:
            rows, traces = [], []
            for line in worker.stdout:
                row = json.loads(line)
                if quorum and row['type'] == 'storage_trace':
                    traces.append(row)
                if row['type'] != 'sample':
                    continue
                rows.append(row)
                if len(rows) == 1:
                    start = time.monotonic_ns()
                    refresh.stdin.write(b'A')
                    refresh.stdin.flush()
                    if refresh.stdout.readline() != b'deferred\n' or worker.poll() is not None:
                        raise RuntimeError('refresh did not defer during active trading')
                    print('deferred in ns',time.monotonic_ns()-start,flush=True)
            if worker.wait() != 0:
                raise RuntimeError('trading failed')
            check(rows, bool(quorum))
            if quorum:
                check_worker_trace(rows, traces)
                for trace in traces:
                    print(json.dumps(trace, separators=(',', ':')))
        refresh.stdin.write(b'R')
        refresh.stdin.flush()
        if refresh.wait() != 0:
            raise RuntimeError('refresh retry failed')
        print('refresh retried and verified after trading')
        return rows


if __name__ == '__main__':
    for sample in exercise(*sys.argv[1:]):
        print(json.dumps(sample,separators=(',',':')))
