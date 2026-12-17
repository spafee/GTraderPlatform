"""Recompute the strict 20/s gate from saved millisecond completion times."""
from bisect import bisect_left
from pathlib import Path
import hashlib
import json
import math
import sys

ROOT = Path(__file__).resolve().parent
CANDIDATE = "5be6377885f77721ad34b45f0981e2f850056a48"


def windows(stamps, seconds):
    stop = 1000 * seconds
    assert len(stamps) == 20 * seconds and stamps == sorted(stamps)
    lag = [stamp - i * 50 for i, stamp in enumerate(stamps)]
    assert min(lag) >= 0
    counts = [bisect_left(stamps, i + 1000) - bisect_left(stamps, i)
              for i in range(stop - 999)]
    low = [i for i, n in enumerate(counts) if n < 20]
    # Independent check. If j was the last completion strictly before s,
    # the twentieth completion at or after s must be earlier than s + 1000.
    losses = []
    for j in range(-1, len(stamps)):
        start = stamps[j] + 1 if j >= 0 else 0
        end = min(stamps[j + 1] if j + 1 < len(stamps) else stop, stop - 1000)
        if j + 20 < len(stamps):
            end = min(end, stamps[j + 20] - 1000)
        losses.extend(range(start, end + 1))
    assert low == losses
    drift = [b - a for a, b in zip(lag, lag[20:])]
    assert bool(low) == (stamps[19] >= 1000 or max(drift) > 0)
    small = 0
    for start in low:
        j = bisect_left(stamps, start) - 1
        if j >= 0 and j + 20 < len(stamps) and max(lag[j:j + 21]) < 50:
            small += 1
    return dict(completed_in_offer_window=bisect_left(stamps, stop),
                rolling_min_1s=min(counts), rolling_min_1s_start_ms=counts.index(min(counts)),
                last_completion_ms=stamps[-1], producer_schedule_lag_peak_ms=max(lag),
                low=len(low), windows=len(counts), low_with_21_lags_below_50=small,
                positive_drift=sum(x > 0 for x in drift), max_drift_ms=max(drift),
                lag_at_least_50=sum(x >= 50 for x in lag))


def from_raw(folder, revision, binary, history, durations):
    report = json.loads((folder / 'persistent-soak-report.json').read_text())
    assert report['require_on_time'] and report['require_rolling_pps'] == 20
    assert [t['duration_seconds'] for t in report['trials']] == durations
    output = []
    new = revision == CANDIDATE
    for t in report['trials']:
        sec = t['duration_seconds']
        file = folder / f'persistent-soak-{sec}s-20pps.jsonl'
        assert t['source_revision'] == revision and t['binary_sha256'] == binary
        assert t['dirty_diff_sha256'] == hashlib.sha256(b'').hexdigest()
        assert t['history_format'] == 'packed-varied-tiered' and t['initial_history_pairs'] == history
        assert t['active_segment_frames'] == 4096 and t['offered_rate_pairs_per_second'] == 20
        assert Path(t['raw_samples']).name == file.name
        with file.open() as stream:
            rows = [x for x in map(json.loads, stream) if x['type'] == 'sample']
        assert [x['completed_pairs'] for x in rows] == list(range(1, 20 * sec + 1))
        stamps = [x['elapsed_ms'] for x in rows]
        gate = windows(stamps, sec)
        for k in ('completed_in_offer_window', 'rolling_min_1s', 'rolling_min_1s_start_ms',
                  'last_completion_ms', 'producer_schedule_lag_peak_ms'):
            assert gate[k] == t[k]
        for i, x in enumerate(rows):
            assert x['gro2_durable_syncs'] == 2 and x['gro2_write_measurement_errors'] == 0
            assert x['gro2_process_roundtrip_ns'] >= x['gro2_process_service_ns'] >= x['gro2_quorum_ns'] > 0
            assert x['gro2_quorum_ns'] == sum(x['gro2_' + phase + '_ns']
                                             for phase in ('observe', 'prepare', 'commit', 'other'))
            j = i % 2048 + 1
            if j == 1:  # First call or actual rotation. Include these in every total.
                continue
            assert x['gro2_cut_store_bytes_read'] == (9360 if new else 10800) * j + 1080
            assert x['gro2_process_requests'] == (15 if new else 16)
            assert x['gro2_quorum_transactions'] == (19 if new else 20)
            assert x['gro2_tiered_checks'] == (16 if new else 17)
            assert x['gro2_active_ready_reads'] == (10 if new else 11)
            assert x['gro2_witness_checks'] == (101 if new else 107)
            assert x['gro2_prepare_calls'] == x['gro2_commit_calls'] == 2
        totals = {k: sum(x['gro2_' + k] for x in rows)
                  for k in ('process_requests', 'quorum_transactions', 'process_read_bytes',
                            'cut_store_bytes_read', 'process_cpu_ns', 'process_roundtrip_ns',
                            'quorum_ns', 'process_service_ns', 'archive_compare_bytes',
                            'witness_syncs', 'audit_payload_bytes', 'durable_syncs', 'pread_calls')}
        for k in ('process_requests', 'quorum_transactions', 'process_read_bytes',
                  'process_cpu_ns', 'process_roundtrip_ns', 'quorum_ns'):
            assert totals[k] == t['gro2_' + k + '_total']
        assert totals['cut_store_bytes_read'] == t['gro2_cut_store_bytes_total']
        service = sorted(x['ready_service_ns'] + x['claim_service_ns'] for x in rows)
        quantiles = [service[math.ceil(q * len(rows)) - 1] for q in (.50, .99, .999)]
        assert quantiles == [t['route_service_pair_' + q + '_ns'] for q in ('p50', 'p99', 'p99_9')]
        groups = {}
        if sec == 300:
            for name, first, last in (('early', 2, 201), ('late', 1849, 2048)):
                part = [x for i, x in enumerate(rows) if first <= i % 2048 + 1 <= last]
                groups[name] = dict(count=len(part),
                                    read_bytes=sum(x['gro2_process_read_bytes'] for x in part),
                                    cpu_ns=sum(x['gro2_process_cpu_ns'] for x in part))
        output.append(dict(seconds=sec, sha256=hashlib.sha256(file.read_bytes()).hexdigest(),
                           gate=gate, totals=totals, service_ns=quantiles,
                           client_rss_bytes=t['rss_observed_peak_bytes'], active_segment=groups,
                           depth=max(x['request_depth'] + x['completion_depth'] + x['unresolved']
                                     for x in rows), elapsed_ms=stamps))
    return output


def main():
    if not __debug__:
        raise RuntimeError('Run with Python assertions enabled')
    data = json.loads((ROOT / 'samples.json').read_text())
    assert len(sys.argv) in (1, 2)
    for label, case in data.items():
        if len(sys.argv) == 2:
            assert from_raw(Path(sys.argv[1]) / label, case['revision'], case['binary_sha256'],
                            case['history'], [t['seconds'] for t in case['trials']]) == case['trials']
        for t in case['trials']:
            stamps = t['elapsed_ms']
            g = windows(stamps, t['seconds'])
            assert t['gate'] == g
            passed = g['completed_in_offer_window'] == len(stamps) and not g['low']
            print(label, t['seconds'], g['completed_in_offer_window'], len(stamps),
                  g['rolling_min_1s'], g['low'], g['windows'], 'PASS' if passed else 'FAIL')
            if t['seconds'] == 300:
                for name, expected in (('early', 600), ('late', 456)):
                    group = t['active_segment'][name]
                    assert group['count'] == expected
                    print(' ', name, expected,
                          f"read MB/pair {group['read_bytes'] / expected / 1e6:.3f}",
                          f"CPU ms/pair {group['cpu_ns'] / expected / 1e6:.3f}")


if __name__ == '__main__':
    main()
