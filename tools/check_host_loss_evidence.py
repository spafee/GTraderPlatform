"""Print and validate the existing CTest simulated takeover samples without rerunning them."""
import json
from pathlib import Path
import re
import sys


# One round of counter_host_loss_v1, including the negative cases. A zero
# exit status alone cannot distinguish an omitted test or a disabled gate.
EXPECTED = {
    'partition': 'ACK', 'loss': 'ACK', 'zero_partition': 'ACK',
    'fresh_disk': 'ACK', 'zero_prefix': 'ACK',
    'rollback': 'BLOCKED', 'corrupt': 'BLOCKED', 'zero_missing_clock': 'BLOCKED',
    'zero_cash': 'BLOCKED', 'no_proof': 'NO_PROOF', 'zero_no_proof': 'NO_PROOF',
    'zero_loss_no_proof': 'NO_PROOF', 'zero_reference': 'REQUERY',
    'zero_changed': 'REQUERY', 'zero_lost_grant': 'UNKNOWN',
}


def verify(log, enforce):
    remaining = EXPECTED.copy()
    active = False
    for line in log:
        if re.match(r'^\d+/\d+ Test: ', line):
            active = line.rstrip().endswith(' Test: counter_host_loss_v1')
        elif line.startswith('<end of output>'):
            active = False
        elif active and line.startswith('{'):
            row = json.loads(line)
            print('counter_host_loss_sample', line.rstrip(), flush=True)
            case = row['case']
            if (row['direction'] != 0 or row['trial'] != 0 or case not in remaining
                    or row['result'] != remaining.pop(case)
                    or row['enforce_performance'] is not enforce):
                raise ValueError(f'inconsistent recovery sample or performance policy: {case}')
            if row['result'] != 'ACK':
                if row['fresh'] is not None or 'fault_to_accept_ns' in row or 'rto_ns' in row:
                    raise ValueError(f'unexpected acceptance: {case}')
                continue
            if case in ('partition', 'zero_partition'):
                # The default CI relay drops one UDP probe in user space.
                # Guest netem and physical failures have separate evidence.
                prefix = int(case == 'partition')
                required = dict(fault='partition', heartbeat_link='loopback_relay',
                                dropped_ping=4, reconnected_pong=5,
                                confirmed_prefix=prefix, local_at_start=prefix,
                                recovered=4 - prefix, reconstructed_from_receiver=4 - prefix,
                                old_submit=904, old_cancel_order=903, old_cancel_request=91,
                                stale_rejected=2, fresh='100000000325', new_facts=4,
                                verified=8, late_hold=4, final_hold=0)
                for key, expected in required.items():
                    if type(row.get(key)) is not type(expected) or row[key] != expected:
                        raise ValueError(f'inconsistent partition evidence: {case} {key}')
                drop = row.get('drop_observed_ns')
                detection = row['phase_ns'].get('detection')
                if (type(drop) is not int or type(detection) is not int
                        or not 0 < drop < 300_000_000 <= detection
                        or row.get('detect_us') != detection // 1000):
                    raise ValueError(f'inconsistent partition timing: {case}')
            first, ack = row['fault_to_accept_ns'], row['rto_ns']
            phases = row['phase_ns']
            if (not 0 < first <= ack or set(phases) != {
                    'detection', 'revoke', 'query', 'rebuild_and_reconcile', 'grant', 'first_accept'}
                    or min(phases.values()) < 0 or sum(phases.values()) != first):
                raise ValueError(f'inconsistent recovery timing: {case}')
            for duration, field in [(first, 'accept_rto_met'), (ack, 'ack_rto_met')]:
                met = duration <= 10_000_000_000
                if row[field] is not met or (enforce and not met):
                    raise ValueError(f'inconsistent or failed recovery gate: {case} {field}')
    if remaining:
        raise ValueError(f'missing recovery samples: {sorted(remaining)}')


if __name__ == '__main__':
    _, filename, platform, config = sys.argv
    if platform not in ('ubuntu-24.04', 'macos-15') or config not in ('Release', 'Debug'):
        raise SystemExit('unknown CI matrix entry')
    with Path(filename).open(errors='replace') as stream:
        verify(stream, platform == 'ubuntu-24.04' and config == 'Release')
