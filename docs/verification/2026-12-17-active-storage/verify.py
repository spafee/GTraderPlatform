"""Recompute the strict 20/s gate from saved millisecond completion times."""
import argparse
from bisect import bisect_left
from pathlib import Path
import hashlib
import json
import math
import re

ROOT = Path(__file__).resolve().parent
CANDIDATE = "5be6377885f77721ad34b45f0981e2f850056a48"
GUARDED = {"1d37475acf19a7088ebd27d789a73804ab158358",
           "3e73889c52f0f49bf0013b58a112890228b839a8"}
PREVIOUS = {"513c9ebc607cf029ed64f9ec2d8e53d5408a7f31",
            "5ab22683f70a8e93c23d3ee492ed25bcd598dabf"}


def check_pair(x, index, revision, prefix_revision):
    # A 4096-frame active segment holds 2048 Ready + Unknown pairs. All
    # offsets below refer to the position in that segment, starting at one.
    rotations, offset = divmod(index, 2048)
    j = offset + 1
    if revision in PREVIOUS:
        cut, requests, witness = 10800 * j + 1080, 16, 107
    elif revision == CANDIDATE:  # #344
        cut, requests, witness = 9360 * j + 1080, 15, 101
    else:
        assert prefix_revision and revision == prefix_revision, revision
        # One fewer Plan after Unknown. Its two full cut reads included
        # the initial 120-byte entry and both records of every pair.
        cut = 9360 * j + 1080 - 2 * 120 * (1 + 2 * j)
        if revision in GUARDED:
            # The two old cut files have 2*j-1 and 2*j records respectively.
            # A fallback is safe but does not qualify for the reduced read count.
            cut -= 120 * ((2 * j - 1) + 2 * j)
        requests, witness = 14, 95
    bootstrap = index == 0
    rotate = index > 0 and offset == 0
    # Bootstrap and rotation have different overheads. Keep both in all
    # totals and check them separately from ordinary within-segment pairs.
    expected = dict(cut_store_bytes_read=cut + 240 * bootstrap + 14259960 * rotate,
                    process_requests=requests + 2 * bootstrap + 6 * rotate,
                    quorum_transactions=requests + 4 + 2 * bootstrap + 8 * rotate,
                    tiered_checks=requests + 1 + 4 * rotate,
                    active_ready_reads=requests - 5,
                    witness_checks=witness + 6 * bootstrap + 69 * rotate,
                    witness_syncs=2 + rotate, prepare_calls=2 + rotate,
                    commit_calls=2 + rotate, other_calls=0)
    expected['observe_calls'] = expected['process_requests']
    assert x['rotations_started'] == x['rotations_finished'] == rotations
    assert x['manifest_commits'] == int(rotate)
    for key, value in expected.items():
        actual = x['gro2_' + key]
        assert actual == value, (revision, index + 1, key, actual, value)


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


def from_raw(folder, revision, binary, history, durations, *, prefix_revision=None):
    report = json.loads((folder / 'persistent-soak-report.json').read_text())
    assert report['require_on_time'] and report['require_rolling_pps'] == 20
    assert [t['duration_seconds'] for t in report['trials']] == durations
    output = []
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
            check_pair(x, i, revision, prefix_revision)
        totals = {k: sum(x['gro2_' + k] for x in rows)
                  for k in ('process_requests', 'quorum_transactions', 'process_read_bytes',
                            'cut_store_bytes_read', 'process_cpu_ns', 'process_roundtrip_ns',
                            'quorum_ns', 'process_service_ns', 'archive_compare_bytes',
                            'witness_syncs', 'audit_payload_bytes', 'durable_syncs', 'pread_calls')}
        for k in ('process_requests', 'quorum_transactions', 'process_read_bytes',
                  'process_cpu_ns', 'process_roundtrip_ns', 'quorum_ns',
                  'process_service_ns', 'witness_syncs', 'audit_payload_bytes', 'pread_calls'):
            assert totals[k] == t['gro2_' + k + '_total']
        assert totals['cut_store_bytes_read'] == t['gro2_cut_store_bytes_total']
        assert totals['archive_compare_bytes'] == t['archive_compare_bytes_total']
        assert totals['durable_syncs'] == t['gro2_successful_durable_syncs_total']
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


def verify(data, raw, *, prefix_revision=None, label_prefix=''):
    for label, case in data.items():
        if raw:
            assert from_raw(raw / label, case['revision'], case['binary_sha256'],
                            case['history'], [t['seconds'] for t in case['trials']],
                            prefix_revision=prefix_revision) == case['trials']
        for t in case['trials']:
            stamps = t['elapsed_ms']
            g = windows(stamps, t['seconds'])
            assert t['gate'] == g
            passed = g['completed_in_offer_window'] == len(stamps) and not g['low']
            print(label_prefix + label, t['seconds'], g['completed_in_offer_window'], len(stamps),
                  g['rolling_min_1s'], g['low'], g['windows'], 'PASS' if passed else 'FAIL')
            if t['seconds'] == 300:
                for name, expected in (('early', 600), ('late', 456)):
                    group = t['active_segment'][name]
                    assert group['count'] == expected
                    print(' ', name, expected,
                          f"read MB/pair {group['read_bytes'] / expected / 1e6:.3f}",
                          f"CPU ms/pair {group['cpu_ns'] / expected / 1e6:.3f}")


def format_samples(data):
    # Keep 20 integer timestamps per line, like the archived samples. No
    # change to the array structure or the original millisecond values.
    text = json.dumps(data, indent=2)
    text = re.sub(r'(?m)^( +)(\d+,(?:\n\1\d+,){18}\n\1\d+,?)$',
                  lambda m: m[1] + ' '.join(m[2].split()), text)
    assert json.loads(text) == data
    return text


def main():
    if not __debug__:
        raise RuntimeError('Run with Python assertions enabled')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('raw', nargs='?', type=Path, help='root of raw trial directories')
    parser.add_argument('--prefix-revision', help='full candidate SHA to compare with #344')
    parser.add_argument('--samples', type=Path, help='saved prefix-read candidate samples')
    parser.add_argument('--baseline-raw', type=Path, help='original #344 raw trial root')
    parser.add_argument('--scales', action='store_true',
                        help='also require both 5/10s Linux sweeps over four history sizes')
    parser.add_argument('--capture', action='store_true',
                        help='emit verified prefix-read samples as JSON on stdout')
    args = parser.parse_args()
    original = json.loads((ROOT / 'samples.json').read_text())
    revision = args.prefix_revision
    if revision is None:
        if args.samples or args.baseline_raw or args.capture or args.scales:
            parser.error('comparison options require --prefix-revision')
        verify(original, args.raw)
        return
    if not re.fullmatch('[0-9a-f]{40}', revision) or revision in PREVIOUS | {CANDIDATE}:
        parser.error('expected a distinct full candidate SHA')
    cases = {label: (41527, [30, 300]) for label in ('mac', 'linux')}
    scales = {f'scale-{run}-{n}': (n, [5, 10])
              for run in (1, 2) for n in (256, 4096, 32768, 41527)}
    if args.scales:
        cases.update(scales)
    controls = {label: original[label] for label in cases}
    assert all(case['revision'] == CANDIDATE for case in controls.values())
    if args.capture:
        if not args.raw or args.samples or args.baseline_raw:
            parser.error('--capture requires a raw root and no other sample inputs')
        data = {}
        for label, (history, durations) in cases.items():
            folder = args.raw / label
            report = json.loads((folder / 'persistent-soak-report.json').read_text())
            binary = report['trials'][0]['binary_sha256']
            trials = from_raw(folder, revision, binary, history, durations,
                              prefix_revision=revision)
            data[label] = dict(revision=revision, binary_sha256=binary, history=history,
                               trials=trials)
    else:
        samples = args.samples or ROOT.parent / '2026-12-17-prefix-reads' / 'samples.json'
        saved = json.loads(samples.read_text())
        assert saved.keys() in (cases.keys(), cases.keys() | scales.keys())
        data = {label: saved[label] for label in cases}
    for label, (history, durations) in cases.items():
        for group, expected in ((data, revision), (controls, CANDIDATE)):
            case = group[label]
            assert case['revision'] == expected and case['history'] == history
            assert re.fullmatch('[0-9a-f]{64}', case['binary_sha256'])
            assert [t['seconds'] for t in case['trials']] == durations
            if label in scales:
                assert case['binary_sha256'] == group['linux']['binary_sha256']
    if args.capture:
        print(format_samples(data))
        return
    verify(controls, args.baseline_raw, label_prefix='#344-')
    verify(data, args.raw, prefix_revision=revision)


if __name__ == '__main__':
    main()
