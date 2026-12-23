#!/usr/bin/env python3
"""Verify paced sidecar traces and emit one JSON object per CSV, including the drain."""

import csv
import json
import sys
from collections import namedtuple


Meta = namedtuple("Meta", "mode interval_ns pause_begin_ns pause_end_ns capacity high low "
                          "syncs verified_facts bytes drained_ns joined_ns")
Tick = namedtuple("Tick", "tick due_ns start_ns done_ns accepted delivered pending credits free "
                          "oldest_ns route_end_ns report_begin_ns report_end_ns "
                          "free_before free_after ack_before ack_after")
Batch = namedtuple("Batch", "first last begin_ns head_begin_ns head_end_ns data_begin_ns data_end_ns end_ns")
PAUSE_MS = dict(normal=0, burst=0, pause=100, overload=600, second=1000, tail=100)


def check(valid, context):
    if not valid:
        raise ValueError(context)


def read(reader, row_type):
    row = next(reader, [])
    offset = int(row_type is Meta)
    check(len(row) == len(row_type._fields) and all(x.isascii() and x.isdecimal() for x in row[offset:]),
          f"invalid {row_type.__name__} at line {reader.line_num}")
    return row_type(*row[:offset], *map(int, row[offset:]))


def stats(values):
    """Nearest-rank p99. Threshold counts are strict. A single batch has no gaps."""
    v = sorted(values)
    return dict(count=len(v), total=sum(v), max=v[-1] if v else None,
                p99=v[-1-len(v)//100] if v else None,
                over_10ms=sum(x > 10_000_000 for x in v), over_50ms=sum(x > 50_000_000 for x in v))


def rates(ns, arrivals, confirmed):
    check(ns > 0, "empty rate window")
    return dict(elapsed_ns=ns, arrivals=arrivals, confirmed=confirmed,
                arrivals_per_s=arrivals*1e9/ns, confirmed_per_s=confirmed*1e9/ns,
                arrival_bytes_per_s=arrivals*236e9/ns, confirmed_bytes_per_s=confirmed*236e9/ns)


def recovery(m, ticks, by_fact):
    if m.mode == "normal":
        return None
    start, end = m.pause_begin_ns, m.pause_end_ns
    if m.mode == "burst":
        start, end = ticks[11999].done_ns, ticks[15999].done_ns
    event = [r for r in ticks if start <= r.start_ns and r.done_ns <= end]
    info = dict(end_ns=end, event_attempts=len(event))
    if not event:
        return dict(info, status="no_event_sample")
    base = event[-1]
    peak = max(r.pending for r in event)
    info.update(pending=base.pending, max_pending=peak, baseline_tick=base.tick)
    if base.pending <= m.low:
        return dict(info, status="never_above_low" if peak <= m.low else "already_low")
    low = next((r for r in ticks[base.tick:] if r.pending <= m.low), None)
    if low is None:
        # Without more input the batch covering this fact suffices to get below low.
        return dict(info, status="drain_only", to_low_upper_ns=by_fact[-m.low-1].end_ns-end)
    return dict(info, status="during_input", to_low_ns=low.done_ns-end, low_tick=low.tick,
                attempts=low.tick-base.tick, pending_at_low=low.pending,
                catchup=rates(low.done_ns-base.done_ns, 2*(low.accepted-base.accepted),
                              low.delivered-base.delivered))


def admission(ticks, low, high):
    """Report observed skips separately from storage ACK and final drain."""
    accepted = pending = episodes = streak = longest = 0
    first_ns = max_resume = None
    before_order = after_order = 0
    for r in ticks:
        if r.accepted == accepted:
            # This probe completes the preceding fill and releases its credits
            # before the next quote. Only the consumer can advance in between.
            check(pending > low, f"skip below low water at tick {r.tick}")
            if not streak:
                # No new publications between attempts. The preceding
                # submit and fill could add at most two facts before ACKs.
                check(before_order+2 >= high, f"skip without high water at tick {r.tick}")
                episodes += 1
                first_ns = r.start_ns
            streak += 1
            longest = max(longest, streak)
        else:
            if streak:
                # The latch may have been set by submit alone: discard
                # can precede ACK publication during the protected fill.
                # Allow that fill plus the two facts from this new order.
                # A protected fill above low extends the latch. When it
                # did not, the post-fill sample includes at most one
                # unpublished ACK and that one fill above low.
                extra_fill = int(before_order+1 >= high and after_order <= low+2)
                check(r.pending <= low+extra_fill+2, f"resume above low water at tick {r.tick}")
                max_resume = max(max_resume or 0, r.route_end_ns-first_ns)
                streak = 0
                # The previous tick can predate the ACKs that allowed
                # resumption. It is not a valid depth for a new episode.
                before_order = min(pending, low+extra_fill)
            else:
                before_order = pending
            after_order = r.pending
        accepted, pending = r.accepted, r.pending
    return dict(episodes=episodes, longest_skipped=longest,
                max_resume_ns=max_resume, trailing_skipped=streak)


def valid_capacity(m, count):
    # Historical traces may contain skips. The full generation must contain
    # one submit and one fill for every scheduled input, even after a stall.
    return (m.capacity == m.high+4 or
            (m.capacity == 5*count > m.high+4 and m.verified_facts == 2*count))


def verify(path):
    with open(path, newline="", encoding="ascii") as file:
        reader = csv.reader(file, strict=True)
        check(next(reader, []) == list(Meta._fields), "metadata header")
        m = read(reader, Meta)
        tail = m.mode == "tail"
        count = 512 if tail else 48000
        check(m.mode in PAUSE_MS and m.low == 1024 and
              valid_capacity(m, count) and
              m.high in (4095, 12287, 24575) and m.interval_ns in (80000, 100000, 125000) and
              (not tail or (m.high, m.interval_ns) == (4095, 125000)), "configuration")
        delay = PAUSE_MS[m.mode]*1_000_000
        check(0 < m.pause_begin_ns <= m.pause_end_ns-delay if delay else
              m.pause_begin_ns == m.pause_end_ns == 0, "injection duration")
        check(m.bytes == 324 + 236*m.verified_facts and
              0 < m.syncs <= m.verified_facts <= min(32*m.syncs, 2*count), "batch or byte count")
        check(next(reader, []) == list(Tick._fields), "tick header")
        ticks = [read(reader, Tick) for _ in range(count)]
        check(next(reader, []) == list(Batch._fields), "batch header")
        batches = [read(reader, Batch) for _ in range(m.syncs)]
        check(next(reader, None) is None, "unexpected trailing rows")

    by_fact, adjusted, other = [], [], []
    previous = injected = 0
    for b in batches:
        check(b.first == len(by_fact)+1 and 1 <= b.last-b.first+1 <= 32 and
              previous <= b.begin_ns <= b.head_begin_ns <= b.head_end_ns <=
              b.data_begin_ns <= b.data_end_ns <= b.end_ns, f"batch at fact {b.first}")
        pause = 0
        if delay and b.head_end_ns <= m.pause_begin_ns < m.pause_end_ns <= b.data_begin_ns:
            # In a long run, pause on the first batch *after* reaching 24,000.
            check(b.first == b.last == 1024 if tail else b.first > 24000 and by_fact[23999].last == b.first-1,
                  "injection position")
            pause = m.pause_end_ns-m.pause_begin_ns
            injected += 1
        adjusted.append(b.end_ns-b.begin_ns-pause)
        other.append(adjusted[-1] - (b.head_end_ns-b.head_begin_ns) - (b.data_end_ns-b.data_begin_ns))
        by_fact.extend([b]*(b.last-b.first+1))
        previous = b.end_ns
    check(injected == bool(delay), "injection must be between the two syncs")
    check(len(by_fact) == m.verified_facts and previous == m.drained_ns, "incomplete drain")

    # Two writer publications per batch: data sync returned, then all ACKs
    # published. The samples bracket each driver's actual read. No inference
    # about cross-core visibility from clock differences or a tolerance.
    ends = [0]+[b.last for b in batches]
    due = done = ack = phase = 0
    starts, calls = [], []
    observed_admission = admission(ticks, m.low, m.high)
    for i, r in enumerate(ticks, 1):
        if i > 1:
            due += m.interval_ns//10 if m.mode == "burst" and 12001 <= i <= 16000 else m.interval_ns
        check(i == r.tick and due == r.due_ns and max(done, due) <= r.start_ns <=
              r.route_end_ns <= r.done_ns, f"schedule at tick {i}")
        new = r.accepted-len(starts)
        check(new in (0, 1) and r.credits == new*4 and ack <= r.delivered <= 2*r.accepted <= len(by_fact)
              and r.pending == 2*r.accepted-r.delivered <= m.capacity, f"counters at tick {i}")
        check(phase <= r.free_before <= r.free_after <= r.ack_before <= r.ack_after <= 2*m.syncs,
              f"writer phase at tick {i}")
        # Discarding a slot may precede publishing the delivered counter by one fact.
        retired = 2*r.accepted-new + r.credits + r.free - m.capacity
        check(max(ack, ends[r.free_before//2]) <= retired <= r.delivered+1 and
              retired <= ends[(r.free_after+1)//2] <= 2*r.accepted-new,
              f"capacity at tick {i}")
        check(ends[r.ack_before//2] <= r.delivered <= ends[(r.ack_after+1)//2] <= 2*r.accepted,
              f"confirmation at tick {i}")
        if new:
            check(r.route_end_ns <= r.report_begin_ns <= r.report_end_ns <= r.done_ns,
                  f"report at tick {i}")
            starts.append(r.start_ns)
            calls.extend(((r.start_ns, r.route_end_ns), (r.report_begin_ns, r.report_end_ns)))
        else:
            check(r.report_begin_ns == r.report_end_ns == 0, f"report on refusal at tick {i}")
        check(r.oldest_ns == (r.done_ns-starts[r.delivered//2] if r.pending else 0),
              f"age at tick {i}")
        done, ack, phase = r.done_ns, r.delivered, r.ack_after
    check(len(calls) == m.verified_facts and m.joined_ns >= done, "missing facts or join")

    # Use differences from a single thread for each bound. Publication
    # precedes the first sync and ACK follows the second. The driver also
    # knows the last sample without an ACK and the first sample with it.
    lower, upper = [], []
    unseen = 0
    for r in [*ticks, None]:
        observed, when = (r.delivered, r.done_ns) if r else (m.verified_facts, m.joined_ns)
        for idx in range(len(lower), observed):
            begin, end = calls[idx]
            b = by_fact[idx]
            lower.append(max(b.data_end_ns-b.head_begin_ns, unseen-end))
            upper.append(when-begin)
            check(lower[-1] <= upper[-1], f"impossible latency at fact {idx+1}")
        if r:
            unseen = r.report_end_ns or r.route_end_ns
    return dict(file=str(path), **m._asdict(), attempts=count, rejected=count-len(starts),
                admission=observed_admission, input=rates(done, len(lower), ack), recovery=recovery(m, ticks, by_fact),
                lag_ns=stats(r.start_ns-r.due_ns for r in ticks), pending_end=ticks[-1].pending,
                max_pending=max(r.pending for r in ticks), min_free=min(r.free for r in ticks),
                max_age_ns=max(r.oldest_ns for r in ticks), tail_ns=m.joined_ns-done if ticks[-1].pending else 0,
                latency_lower_ns=stats(lower), latency_upper_ns=stats(upper),
                worst_fact=upper.index(max(upper))+1, batch_ex_pause_ns=stats(adjusted),
                batch_ns=stats(b.end_ns-b.begin_ns for b in batches),
                longest_batch=batches[adjusted.index(max(adjusted))]._asdict(),
                head_sync_ns=stats(b.head_end_ns-b.head_begin_ns for b in batches),
                data_sync_ns=stats(b.data_end_ns-b.data_begin_ns for b in batches),
                other_ns=stats(other), gap_ns=stats(b.begin_ns-a.end_ns for a, b in zip(batches, batches[1:])))


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("usage: verify_sidecar_sync_v1.py TRACE.csv [TRACE.csv ...]")
    for filename in sys.argv[1:]:
        try:
            print(json.dumps(verify(filename)))
        except (OSError, ValueError, csv.Error) as exc:
            sys.exit(f"{filename}: {exc}")
