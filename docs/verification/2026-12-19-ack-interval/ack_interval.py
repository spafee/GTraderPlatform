"""Relate driver-observed ACK advances to writer batches in verified Linux --sync-trace captures."""
import argparse
from bisect import bisect_left
import csv
import gzip
from hashlib import sha256
import io
import json
from pathlib import Path
import sys
import tempfile
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
from verify_sidecar_sync_v1 import Batch, Tick, read, verify


def describe_batch(batches, index, report):
    b = batches[index]
    parts = dict(before_head=b.head_begin_ns - b.begin_ns,
                 head_sync=b.head_end_ns - b.head_begin_ns,
                 between_syncs=b.data_begin_ns - b.head_end_ns,
                 data_sync=b.data_end_ns - b.data_begin_ns,
                 after_data=b.end_ns - b.data_end_ns)
    start, stop = report["pause_begin_ns"], report["pause_end_ns"]
    injected = stop - start if b.head_end_ns <= start < stop <= b.data_begin_ns else 0
    return dict(number=index+1, facts=[b.first, b.last], duration_ns=b.end_ns-b.begin_ns,
                parts_ns=parts, injected_ns=injected)


def sampled_interval(ticks, batches, report):
    # Only consecutive changes visible at the end of actual driver polls.
    # Do not synthesize a poll at startup or at the end of the drain.
    advances = []
    previous = 0
    for index, tick in enumerate(ticks):
        if tick.delivered > previous:
            advances.append(index)
            previous = tick.delivered
    if len(advances) < 2:
        return None
    i, j = max(zip(advances, advances[1:]), key=lambda pair: ticks[pair[1]].done_ns - ticks[pair[0]].done_ns)
    a, b = ticks[i], ticks[j]
    ends = [row.last for row in batches]
    # Match newly visible facts, including partial batches at either end.
    left = bisect_left(ends, a.delivered+1)
    right = bisect_left(ends, b.delivered)
    longest = max(range(left, right+1), key=lambda k: batches[k].end_ns-batches[k].begin_ns)
    poll = max(ticks[k].done_ns-ticks[k-1].done_ns for k in range(i+1, j+1))
    return dict(interval_ns=b.done_ns-a.done_ns, ticks=[a.tick, b.tick], max_poll_interval_ns=poll,
                delivered=[a.delivered, b.delivered], batch_range=[left+1, right+1],
                phase_bounds=[[t.ack_before, t.ack_after] for t in (a, b)],
                partial_start=a.delivered >= batches[left].first, partial_end=b.delivered < ends[right],
                longest_batch=describe_batch(batches, longest, report))


def writer_interval(batches, report):
    if len(batches) < 2:
        return None
    index = max(range(1, len(batches)), key=lambda i: batches[i].end_ns-batches[i-1].end_ns)
    prev, current = batches[index-1], batches[index]
    return dict(interval_ns=current.end_ns-prev.end_ns, between_batches_ns=current.begin_ns-prev.end_ns,
                batch=describe_batch(batches, index, report))


def audit(path):
    raw = path.read_bytes()
    payload = gzip.decompress(raw) if path.suffix == ".gz" else raw
    # The existing parser accepts paths. Verify and analyze the same immutable bytes.
    with tempfile.TemporaryDirectory() as directory:
        snapshot = Path(directory) / "trace.csv"
        snapshot.write_bytes(payload)
        report = verify(snapshot)
    rows = csv.reader(io.StringIO(payload.decode("ascii"), newline=""), strict=True)
    for _ in range(3):
        next(rows)
    ticks = [read(rows, Tick) for _ in range(report["attempts"])]
    next(rows)
    batches = [read(rows, Batch) for _ in range(report["syncs"])]
    return dict(file_sha256=sha256(raw).hexdigest(), csv_sha256=sha256(payload).hexdigest(),
                mode=report["mode"], interval_ns=report["interval_ns"], capacity=report["capacity"],
                attempts=report["attempts"], rejected=report["rejected"], verified_facts=report["verified_facts"],
                max_pending=report["max_pending"], max_age_ns=report["max_age_ns"],
                sampled=sampled_interval(ticks, batches, report), writer=writer_interval(batches, report),
                unseen_at_last_tick=report["pending_end"],
                join_after_last_tick_ns=report["joined_ns"]-ticks[-1].done_ns)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("traces", nargs="+", type=Path, help="complete .csv or .csv.gz captures")
    args = parser.parse_args()
    for path in args.traces:
        try:
            print(json.dumps(dict(file=path.name, **audit(path))))
        except (OSError, EOFError, ValueError, csv.Error, zlib.error) as error:
            sys.exit(f"{path}: {error}")


if __name__ == "__main__":
    main()
