"""Exercise two live senders against one offline, independently fenced receiver."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import signal
import subprocess
import time

from counter_cold_takeover_v1_test import check, expired, receive, send


@contextlib.contextmanager
def process(program, *args, pass_fds=()):
    with subprocess.Popen([program, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, pass_fds=pass_fds) as child:
        try:
            yield child
            child.stdin.close()
            status = child.wait(timeout=10)
            check(status == 0 and not child.stdout.read(1), (child.args, status))
        finally:
            if child.poll() is None:
                child.kill()


@contextlib.contextmanager
def channels(program, case):
    # Only the coordinator writes these pipes. No actor inherits an endpoint
    # or chooses a channel by supplying a field in a command.
    with contextlib.ExitStack() as stack:
        readers, writers = [], []
        for _ in range(2):
            read_fd, write_fd = os.pipe()
            readers.append(stack.enter_context(os.fdopen(read_fd, "rb")))
            writers.append(stack.enter_context(os.fdopen(write_fd, "wb", buffering=0)))
        fds = tuple(reader.fileno() for reader in readers)
        with process(program, case, *map(str, fds), pass_fds=fds) as receiver:
            for reader in readers:
                reader.close()
            yield receiver, writers[0], writers[1]


def expect(child, *fields):
    actual = receive(child)
    check(actual == list(map(str, fields)), (child.args, fields, actual))


def command(child, quote, order, token, cancel=0):
    row = receive(child)
    slot = order - 902
    expected = (4 if cancel else 1, quote, cancel or 301 + slot, cancel, 86 + slot,
                99 + quote, 1, 10, order, 1, 802 + slot, 7, 99, 4, token, 1, 100, 31,
                100000000000 + (quote - 1) * 64 + slot)
    # Check the actual sender evidence, then relay it unchanged. These are
    # virtual feed ticks, independent of the elapsed time measured below.
    timing = (0, 0, 0, 0) if cancel else (99 + quote, 100 + quote, 104 + quote, 10)
    hop = {91: 109, 92: 120}[cancel] if cancel else {1: 108, 3: 108, 5: 109, 6: 110}[quote]
    wire = ["ORDER", *map(str, expected), "CLOCK", *map(str, timing), str(hop)]
    check(row == wire, (child.args, wire, row))
    return row


def relay(pipe, row):
    data = (" ".join(row) + "\n").encode("ascii")
    check(pipe.write(data) == len(data), ("short command", row))


def expiry_control(source, receiver):
    # No wall-clock sleep and no extra RTO sample. The second hop observes
    # the first command exactly one virtual tick after its exchange deadline.
    with channels(receiver, "expired_delivery") as (end, pipe, _), process(source, "abrupt") as old:
        relay(pipe, command(old, 1, 902, 1))
        relay(pipe, command(old, 3, 903, 2))
        expect(end, "ISOLATED", "EXPIRED", 0, 0)
        send(old, "STOP")
        expect(old, "REAPED")


def resume(old, pipe, result):
    send(old, "RESUME")
    submit = command(old, 5, 904, 3)
    cancel = command(old, 3, 903, 2, cancel=91)
    expect(old, "PENDING")
    relay(pipe, submit)
    relay(pipe, cancel)
    result.update(old_submit=int(submit[9]), old_cancel_order=int(cancel[9]),
                  old_cancel_request=int(cancel[4]))


def snapshot(end, tag, position, held, facts):
    # One frozen receiver is the only writer. The relay never maintains
    # orders, allocates exchange IDs, applies fills or computes a cash balance.
    row = receive(end)
    check(row[:4] == [tag, str(position), str(held), str(facts)], row)
    if tag == "QUERY":
        check(row[4:6] == ["CUT", "204"], row)
    else:
        check(row[4:14] == ["SEALED", "43", "205", "3", str(facts - 4),
                            "1", "1", "1", "CUT", "205"], row)
    return row[4:]


def exercise(source, target, receiver, case, result):
    killed = case == "abrupt"
    mode = "abrupt" if killed else "live"
    with channels(receiver, case) as (end, old_pipe, new_pipe), process(source, mode) as old:
        relay(old_pipe, command(old, 1, 902, 1))
        relay(old_pipe, command(old, 3, 903, 2))
        live = receive(end)
        check(live == ["LIVE", "4", "4", "T1"], live)
        # A fixed independent feed barrier survives total loss of the old
        # sender. No query, acknowledgement or last quote from it is needed.
        seq, barrier = 5, 105
        result.update(last_quote=seq, quote_barrier=barrier)
        if killed:
            start = time.monotonic_ns()
            send(old, "STOP")
            expect(old, "REAPED")
            result.update(reaped_us=(time.monotonic_ns() - start) // 1000)
        else:
            send(old, "CONFIRMED", live[-1])
            expect(old, "LIVE", 4, 104)
            if case == "queued":
                resume(old, old_pipe, result)
            start = time.monotonic_ns()
        send(end, "REVOKE", seq, barrier)
        proof = receive(end)
        if case == "no_proof":
            check(proof == ["NO_PROOF"], proof)
            # Neither a query nor a grant goes to a successor.
            send(old, "STOP")
            expect(old, "STOPPED")
            result.update(result="NO_PROOF", new_order=None, fresh=None)
            return
        late = case == "late"
        clock = 110 if case in ("later_clock", "changed_clock") else 108
        check(proof == ["FROZEN", "42", "43", "5", "105", str(clock), "204", "2", str(1 + late),
                        "1", "1", "1"], proof)
        position, held, facts = 4 + late, 4 - late, 4 + late
        query = snapshot(end, "QUERY", position, held, facts)
        result.update(receiver_ns=clock)
        coverage = {"missing": -3, "partial": -2, "unsealed": -1, "missing_clock": 5}
        blocked = case == "cash" or case in coverage
        if case == "before" or blocked:
            resume(old, old_pipe, result)
            expect(end, "FENCED", 2)

        # Tamper after the receiver generated the response. Changed trade
        # IDs, prices or matching exchange IDs can preserve every total.
        altered = case in ("trade_id", "price", "exchange", "reference", "changed_clock")
        if case in coverage:
            proof[coverage[case]] = "0"
        elif case == "changed_clock":
            proof[5] = "108"
        elif case == "cash":
            query[-5] = str(int(query[-5]) + 1)
        elif case == "trade_id":
            query[query.index("T1")] = "X1"
        elif case == "price":
            query[query.index("T1") + 2] = "98"
        elif case == "exchange":
            query = ["EX9" if value == "EX1" else value for value in query]
        elif case == "reference":
            # Another valid number in the same range, different quote.
            query[query.index("100000000129")] = "100000000193"
        result.update(issuer_list_rows=0, position=position, held=held)
        with process(target, "successor") as new:
            send(new, *proof)
            send(new, *query)
            if blocked:
                reason = "MISMATCH" if case == "cash" else "INCOMPLETE"
                expect(new, "BLOCKED", reason)
                send(end, "SKIP")
                expect(end, "CLOSED", position, held, facts)
                result.update(result=reason, new_order=None, fresh=None)
            else:
                receipt = receive(new)
                check(receipt[:3] == ["READY", str(position), str(held)], receipt)
                send(end, *receipt)
                if altered or case in ("changed", "lost_grant"):
                    if case == "lost_grant":
                        expect(end, "UNCONFIRMED")
                        reason, status = "UNKNOWN", "NO_GRANT"
                    else:
                        expect(end, "REQUERY")
                        reason, status = "REQUERY", "CUT_CHANGED"
                        if case == "changed":
                            position, held, facts = 5, 3, 5
                    send(new, reason)
                    expect(new, "ISOLATED", status)
                    resume(old, old_pipe, result)
                    expect(end, "FENCED", 2)
                    expect(end, "CLOSED", position, held, facts)
                    result.update(result=reason, new_order=None, fresh=None)
                else:
                    expect(end, "ACTIVE", 43)
                    result.update(grant_us=(time.monotonic_ns() - start) // 1000)
                    if late:
                        resume(old, old_pipe, result)
                    if case == "queued" or late:
                        expect(end, "FENCED", 2)
                    send(new, "ACTIVE")
                    fresh = command(new, 6, 907, 3)
                    relay(new_pipe, fresh)
                    ref = "100000000325"
                    expect(end, "ACCEPTED", 907, ref)
                    result.update(accepted_us=(time.monotonic_ns() - start) // 1000)
                    if case in ("after", "reopen_exchange"):
                        resume(old, old_pipe, result)
                        expect(end, "FENCED", 2)
                    fill = receive(end)
                    check(fill == ["FILL", ref, "4", "99", "T3" if late else "T2"], fill)
                    send(new, *fill)
                    position += 4
                    facts += 2
                    final = snapshot(end, "CLOSED", position, held, facts)
                    if case == "reopen_exchange":
                        final = ["EX9" if value == "EX1" else value for value in final]
                    send(new, *final)
                    readback = receive(new)
                    check(readback[0] == "READBACK", readback)
                    send(end, *readback)
                    verdict = receive(end)
                    check(verdict == ["DIFFERENT" if case == "reopen_exchange" else "MATCH"], verdict)
                    send(new, *verdict)
                    result.update(trade_id=fill[-1], new_quote=int(fresh[2]), new_order=int(fresh[9]),
                                  fresh=ref)
                    if case == "reopen_exchange":
                        expect(new, "ISOLATED", "READBACK")
                        result.update(reopened=False, result="READBACK_MISMATCH")
                    else:
                        expect(new, "VERIFIED", fill[-1], facts)
                        expect(new, "ACK", position, held, facts)
                        result.update(reopened=True, result="ACK",
                                      ack_us=(time.monotonic_ns() - start) // 1000)

        if not killed:
            check(old.poll() is None, "old sender died before STOP")
            send(old, "STOP")
            expect(old, "STOPPED")
        result.update(fenced=0 if killed else 2, final=position, reserved=held, facts=facts)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("actor", type=Path)
    parser.add_argument("receiver", type=Path)
    parser.add_argument("--peer", type=Path)
    parser.add_argument("--rounds", type=int, default=1)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    signal.signal(signal.SIGALRM, expired)
    receiver = args.receiver.resolve(strict=True)
    actors = [args.actor.resolve(strict=True)]
    if args.peer:
        actors.append(args.peer.resolve(strict=True))
    for direction, source in enumerate(actors):
        target = actors[-1 - direction]
        signal.alarm(35)
        try:
            expiry_control(source, receiver)
        finally:
            signal.alarm(0)
        for trial in range(args.rounds):
            cases = ("abrupt", "before", "queued", "after", "late")
            if trial == 0:
                cases += ("cash", "missing", "changed", "lost_grant",
                          "trade_id", "price", "exchange", "reference",
                          "partial", "unsealed", "no_proof", "reopen_exchange",
                          "missing_clock", "changed_clock", "later_clock")
            for case in cases:
                result = dict(direction=direction, case=case, trial=trial)
                signal.alarm(35)
                try:
                    exercise(source, target, receiver, case, result)
                finally:
                    signal.alarm(0)
                print(json.dumps(result), flush=True)


if __name__ == "__main__":
    main()
