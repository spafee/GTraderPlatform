"""Check recorded offline takeovers. The CLI reads a single CTest log."""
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


def parse_evidence(line):
    """Reject conflicting fields before JSON decoding can discard any value."""
    def unique(pairs):
        result = dict(pairs)
        if len(result) != len(pairs):
            raise ValueError("duplicate evidence field")
        return result

    return json.loads(line, object_pairs_hook=unique)


def check_recovery(row, *, enforce, heartbeat, kill_fault='kill'):
    """Check one expected outcome. The caller fixes the transport, never the sample."""
    case, result = row['case'], row['result']
    prefix = int(not case.startswith('zero_'))
    killed = case in ('loss', 'fresh_disk', 'zero_prefix', 'zero_loss_no_proof', 'loss_corrupt')
    detect = row.get('detect_us')
    if type(detect) is not int or detect < 300_000:
        raise ValueError(f'invalid suspicion time: {case}')
    if killed:
        off = row.get('off_us')
        if type(off) is not int or not 0 <= off <= detect:
            raise ValueError(f'unconfirmed process exit before suspicion: {case}')
    elif 'off_us' in row:
        raise ValueError(f'unexpected process exit: {case}')

    required = dict(fault=kill_fault if killed else 'partition', confirmed_prefix=prefix)
    if result == 'ACK':
        # Fresh disk retains a confirmed prefix in the independent copy only.
        required.update(fresh='100000000325', local_at_start=int(case in ('partition', 'loss')),
                        recovered=4 - prefix, reconstructed_from_receiver=4 - prefix,
                        new_facts=4, verified=8, stale_rejected=0 if killed else 2,
                        late_hold=4, final_hold=0)
        check_timing(row, enforce)
        if not killed and heartbeat is not None:
            # The three-host matrix withholds probes at the coordinator.
            # Only loopback and netem independently observe the dropped probe.
            if heartbeat == 'netem':
                required['fault'] = 'heartbeat_netem'
            required.update(heartbeat_link=heartbeat, dropped_ping=4, reconnected_pong=5)
            drop = row.get('drop_observed_ns')
            if type(drop) is not int or not 0 < drop < 300_000_000:
                raise ValueError(f'inconsistent partition timing: {case}')
    else:
        if row['fresh'] is not None or row.keys() & {
                'grant_us', 'accepted_us', 'fault_to_accept_ns', 'phase_ns', 'rto_ns',
                'durable_us', 'protected_us', 'accept_rto_met', 'ack_rto_met'}:
            raise ValueError(f'unexpected acceptance: {case}')
        if result == 'BLOCKED':
            reason = {'zero_missing_clock': 'INCOMPLETE', 'zero_cash': 'MISMATCH'}.get(case, 'PREFIX')
            required.update(reason=reason, held=4, facts=4, stale_rejected=0 if prefix else 2)
        elif result in ('REQUERY', 'UNKNOWN'):
            late = int(case == 'zero_changed')
            required.update(position=4 + late, held=4 - late, facts=4 + late, stale_rejected=2)

    if 'heartbeat_link' not in required and row.keys() & {
            'heartbeat_link', 'dropped_ping', 'reconnected_pong', 'drop_observed_ns'}:
        raise ValueError(f'unexpected heartbeat evidence: {case}')
    if required.get('stale_rejected') == 2:
        required.update(old_submit=904, old_cancel_order=903, old_cancel_request=91)
    # Conflicting outcomes cannot coexist, even if one set of facts matches.
    outcome = {'held', 'facts', 'position', 'reason', 'stale_rejected', 'old_submit',
               'old_cancel_order', 'old_cancel_request', 'new_facts', 'verified', 'late_hold',
               'final_hold', 'recovered', 'reconstructed_from_receiver', 'local_at_start'}
    if (row.keys() & outcome) - required.keys():
        raise ValueError(f'contradictory recovery evidence: {case}')
    for key, expected in required.items():
        if type(row.get(key)) is not type(expected) or row[key] != expected:
            raise ValueError(f'inconsistent recovery evidence: {case} {key}')


def check_observations(row):
    """Validate the coordinator's startup and heartbeat trace for one placement."""
    initial = 'SYNCED' if row['confirmed_prefix'] else 'UNWRITTEN'
    tags = ['LIVE', initial, 'LIVE'] + ['PING', 'PONG'] * 3 + ['PING', 'SUSPECT']
    events = row.get('observed_us')
    if not isinstance(events, list) or len(events) != len(tags):
        raise ValueError('missing heartbeat observations')
    previous = 0
    for event, wanted in zip(events, tags):
        if (not isinstance(event, list) or len(event) != 2 or event[0] != wanted
                or type(event[1]) is not int or event[1] < previous):
            raise ValueError(f'invalid heartbeat observation: {wanted}')
        previous = event[1]
    # The coordinator starts the timer before PING 4 and stops it
    # after SUSPECT. Subtracting truncated timestamps can add 1 us.
    if events[-1][1] - events[-2][1] > row['detect_us'] + 1:
        raise ValueError('heartbeat observation outside detection interval')


def check_timing(row, enforce):
    case = row['case']
    first, ack = row.get('fault_to_accept_ns'), row.get('rto_ns')
    phases = row.get('phase_ns')
    if (type(first) is not int or type(ack) is not int or not 0 < first <= ack
            or not isinstance(phases, dict) or set(phases) != {
            'detection', 'revoke', 'query', 'rebuild_and_reconcile', 'grant', 'first_accept'}
            or any(type(t) is not int or t < 0 for t in phases.values())
            or sum(phases.values()) != first or row['detect_us'] != phases['detection'] // 1000):
        raise ValueError(f'inconsistent recovery timing: {case}')
    # All four markers use the same clock, truncated to microseconds.
    # The protective cancel is deliberately outside the ACK budget.
    markers = ('grant_us', 'accepted_us', 'durable_us', 'protected_us')
    if (any(type(row.get(key)) is not int for key in markers)
            or row['grant_us'] != (first - phases['first_accept']) // 1000
            or row['accepted_us'] != first // 1000
            or not row['accepted_us'] <= row['durable_us'] <= ack // 1000 <= row['protected_us']):
        raise ValueError(f'inconsistent receipt timeline: {case}')
    for duration, field in [(first, 'accept_rto_met'), (ack, 'ack_rto_met')]:
        met = duration <= 10_000_000_000
        if row.get(field) is not met or (enforce and not met):
            raise ValueError(f'inconsistent or failed recovery gate: {case} {field}')


def verify(log, enforce):
    remaining = EXPECTED.copy()
    seen = active = False
    for line in log:
        line = line.strip()
        header = re.fullmatch(r'\d+/\d+\s+Test:\s+(.+)', line)
        if header:
            active = header[1] == 'counter_host_loss_v1'
            if active:
                # Two partial executions must never constitute one complete run.
                if seen:
                    raise ValueError('multiple counter_host_loss_v1 test sections')
                seen = True
        elif line.startswith('<end of output>'):
            active = False
        elif active and line.startswith('{'):
            row = parse_evidence(line)
            print('counter_host_loss_sample', line, flush=True)
            case = row['case']
            if (any(type(row[k]) is not int or row[k] != 0 for k in ('direction', 'trial'))
                    or case not in remaining
                    or row['result'] != remaining.pop(case)
                    or row['enforce_performance'] is not enforce):
                raise ValueError(f'inconsistent recovery sample or performance policy: {case}')
            check_recovery(row, enforce=enforce, heartbeat='loopback_relay')
    if remaining:
        raise ValueError(f'missing recovery samples: {sorted(remaining)}')


if __name__ == '__main__':
    _, filename, platform, config = sys.argv
    if platform not in ('ubuntu-24.04', 'macos-15') or config not in ('Release', 'Debug'):
        raise SystemExit('unknown CI matrix entry')
    with Path(filename).open(errors='replace') as stream:
        verify(stream, platform == 'ubuntu-24.04' and config == 'Release')
