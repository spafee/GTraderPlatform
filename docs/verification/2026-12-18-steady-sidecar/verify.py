"""Check steady-sidecar traces. Print one JSON object per file, no performance verdict.

Fact rates exclude headers. Depth, age and deltas use attempt completions.
Catch-up runs from the last sample through event end to the first low sample
while feeding. Time to low starts at event end. Free slots use handoff/refusal.
Reentry spans the first refused start to the first subsequent success completion.
"""
import csv
import json
import sys
from collections import namedtuple

Meta = namedtuple('Meta', 'mode interval_ns pause_begin_ns pause_end_ns capacity high low syncs verified_facts bytes drained_ns')
Tick = namedtuple('Tick', 'tick due_ns start_ns done_ns accepted delivered pending credits free oldest_ns')


def rates(ns, orders, confirmed):
    assert ns > 0
    return dict(elapsed_ns=ns, arrivals=2*orders, confirmed=confirmed,
                arrivals_per_s=2*orders*1e9/ns, confirmed_per_s=confirmed*1e9/ns,
                arrival_bytes_per_s=2*orders*236e9/ns, confirmed_bytes_per_s=confirmed*236e9/ns)


def burst_delivery(rows):
    """Measure only the planned burst cohort inside its original half-open window."""
    cohort = rows[12000:16000]
    step = cohort[1].due_ns - cohort[0].due_ns
    end = cohort[-1].due_ns + step
    started = sum(r.start_ns < end for r in cohort)
    finished = sum(r.done_ns < end for r in cohort)
    accepted = (cohort[finished-1].accepted if finished else rows[11999].accepted) - rows[11999].accepted
    return dict(window_ns=end-cohort[0].due_ns, planned=len(cohort), started=started,
                finished=finished, accepted_finished=accepted,
                not_started=len(cohort)-started, in_progress=started-finished,
                last_finish_after_window_ns=max(0, cohort[-1].done_ns-end))


def recovery(m, rows):
    if m.mode == 'normal':
        return None
    if m.mode == 'burst':
        event = rows[12000:16000]
        start, end = rows[11999].done_ns, event[-1].done_ns
    else:
        start, end = m.pause_begin_ns, m.pause_end_ns
        event = [r for r in rows if start <= r.start_ns and r.done_ns <= end]
        if not event:
            return dict(status='no_event_sample', event_attempts=0)
        frozen = event[0].delivered
        assert 24000 <= frozen < 24032 and all(r.delivered == frozen for r in event)
    # Last sample before release and first subsequent sample at or below low.
    base = event[-1]
    before = rows[event[0].tick-2].accepted if event[0].tick>1 else 0
    seconds = (end-start)/1e9
    assert seconds > 0
    result = dict(end_ns=end, baseline_tick=base.tick, pending=base.pending,
                  event_attempts=len(event), event_attempts_per_s=len(event)/seconds,
                  event_accepted_per_s=(base.accepted-before)/seconds,
                  event_max_lag_ns=max(r.start_ns-r.due_ns for r in event),
                  max_pending=max(r.pending for r in event))
    if base.pending <= m.low:
        return dict(result, status='never_above_low' if result['max_pending'] <= m.low else 'already_low')
    low = next((r for r in rows[base.tick:] if r.pending <= m.low), None)
    if low is None:
        return dict(result, status='not_recovered_during_input')
    return dict(result, status='recovered', low_tick=low.tick, to_low_ns=low.done_ns-end,
                pending_at_low=low.pending, attempts=low.tick-base.tick,
                catchup=rates(low.done_ns-base.done_ns, low.accepted-base.accepted,
                              low.delivered-base.delivered))


def verify(path, *, interval_ns=125000, attempts=48000, pressure=False):
    with open(path, newline='') as f:
        reader = csv.reader(f)
        assert tuple(next(reader)) == Meta._fields
        values = next(reader)
        m = Meta(values[0], *map(int, values[1:]))
        assert tuple(next(reader)) == Tick._fields
        rows = [Tick(*map(int, row)) for row in reader]
    assert len(rows) == attempts and m.interval_ns == interval_ns
    if pressure:
        assert m.mode in ("normal", "pause", "overload")
        assert m.high in (4095, 12287, 24575) and m.capacity in (m.high + 4, 5*attempts) and m.low == 1024
    if m.capacity > m.high + 4:
        assert m.verified_facts == 2*attempts
    assert 0 <= m.low < m.high <= m.capacity
    assert m.bytes == 324 + 236*m.verified_facts and 0 < m.syncs <= m.verified_facts <= 32*m.syncs
    if m.mode in ('pause','overload'):
        delay = 100000000 if m.mode == 'pause' else 600000000
        assert 0 < m.pause_begin_ns <= m.pause_end_ns-delay and m.pause_end_ns <= m.drained_ns
    else:
        assert m.mode in ('normal','burst') and m.pause_begin_ns == m.pause_end_ns == 0
    accepted = []
    due = done = ack = 0
    rejected = resumed = None
    for i,r in enumerate(rows, 1):
        if i > 1:
            due += 12500 if m.mode == 'burst' and 12001 <= i <= 16000 else m.interval_ns
        assert r.tick == i and r.due_ns == due and max(done,due) <= r.start_ns <= r.done_ns, i
        new = r.accepted-len(accepted)
        assert new in (0,1) and r.credits == 4*new and ack <= r.delivered <= 2*r.accepted, i
        assert 0 <= r.pending == 2*r.accepted-r.delivered <= m.capacity, i
        # A single dequeue may precede publication of its delivered counter.
        published = 2*r.accepted-new
        at_handoff = published+r.credits+r.free-m.capacity
        assert r.free >= 0 and ack <= at_handoff <= min(published,r.delivered+1), i
        if new:
            accepted.append(r.start_ns)
            if rejected is not None and resumed is None:
                resumed = r.done_ns
        elif rejected is None:
            rejected = r.start_ns
        assert r.oldest_ns == (r.done_ns-accepted[r.delivered//2] if r.pending else 0), i
        done, ack = r.done_ns, r.delivered
    assert m.verified_facts == 2*len(accepted) and m.drained_ns >= accepted[-1]
    lag = sorted(r.start_ns-r.due_ns for r in rows)
    result = dict(file=str(path), **m._asdict(), attempts=len(rows), rejected=len(rows)-len(accepted),
                first_refused_ns=rejected, first_resumed_ns=resumed,
                reentry_ns=resumed-rejected if resumed is not None else None,
                lag_p99_ns=lag[-1-len(lag)//100], lag_max_ns=lag[-1],
                max_pending=max(r.pending for r in rows), max_age_ns=max(r.oldest_ns for r in rows),
                min_free=min(r.free for r in rows), pending_end=rows[-1].pending,
                tail_ns=max(0,m.drained_ns-done), input=rates(done,len(accepted),ack),
                recovery=recovery(m,rows),
                planned_burst=burst_delivery(rows) if m.mode == "burst" else None)

    if pressure:
        end = len(rows)*interval_ns
        finished = sum(r.done_ns < end for r in rows)
        accepted_end = rows[finished-1].accepted if finished else 0
        # Exclude fast refusals from service latency. Do include them in the
        # offered load, and account separately for driver spill past the end.
        service = sorted(r.done_ns-r.start_ns for r in rows if r.credits)
        result.update(started=sum(r.start_ns < end for r in rows), finished=finished,
                      accepted_end=accepted_end, refused_end=finished-accepted_end,
                      accepted_per_s=accepted_end*1e9/end,
                      service_p99_ns=service[(len(service)*99+99)//100-1],
                      mean_batch=m.verified_facts/m.syncs,
                      end_pending_sample=rows[finished-1].pending if finished else None)
    return result


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) < 2:
        raise SystemExit('python3 verify.py pathA.csv [pathB.csv ...] (assertions required)')
    for filename in sys.argv[1:]:
        print(json.dumps(verify(filename)))
