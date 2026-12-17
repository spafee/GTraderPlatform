"""Exercise two live senders against one offline, independently fenced receiver."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import signal
import subprocess

from counter_cold_takeover_v1_test import Venue, check, expired, receive, send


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
                99 + quote, 1, 10, order, 1, 802 + slot, 7, 99, 4, token, 1, 100, 31)
    check(row == ["ORDER", *map(str, expected)], (child.args, expected, row))
    return row


def relay(pipe, row):
    data = (" ".join(row) + "\n").encode("ascii")
    check(pipe.write(data) == len(data), ("short command", row))


def buy(venue, row):
    quote, order = int(row[2]), int(row[9])
    ref = 100000000000 + (quote - 1) * 64 + order - 902
    return venue.buy(("BUY", str(ref), row[14], row[17]))


def resume(old, pipe, result):
    send(old, "RESUME")
    submit = command(old, 5, 904, 3)
    cancel = command(old, 3, 903, 2, cancel=91)
    expect(old, "PENDING")
    relay(pipe, submit)
    relay(pipe, cancel)
    result.update(old_submit=int(submit[9]), old_cancel_order=int(cancel[9]),
                  old_cancel_request=int(cancel[4]))


def exercise(source, target, receiver, case, result):
    venue = Venue()
    with channels(receiver, case) as (end, old_pipe, new_pipe), process(source, "live") as old:
        one = command(old, 1, 902, 1)
        two = command(old, 3, 903, 2)
        first, second = buy(venue, one), buy(venue, two)
        relay(old_pipe, one)
        relay(old_pipe, two)
        expect(end, "LIVE", 4, 4)
        send(old, "CONFIRMED")
        venue.fill(first, 4, 99)
        tag, seq, barrier, *issued = receive(old)
        check((tag, seq, barrier) == ("LIVE", "4", "104") and issued == [first, second], issued)

        # The independent feed closes generation 42 at q5/105, including
        # messages buffered before revoke. Retire that quote even when the
        # old actor only processes its copy after the handoff.
        seq, barrier = int(seq) + 1, int(barrier) + 1
        result.update(last_quote=seq, quote_barrier=barrier)
        if case == "queued":
            # Place the complete pair in the old pipe before the receiver
            # freezes. It must still be rejected when read after activation.
            resume(old, old_pipe, result)
        send(end, "REVOKE")
        if case == "late":
            venue.fill(second, 1, 98)
        expect(end, "FROZEN", venue.position, venue.frozen)
        if case in ("before", "cash", "missing"):
            resume(old, old_pipe, result)
            expect(end, "FENCED", 2)

        # Use the issuer's independent list, even if the venue can supply a
        # complete set of orders and fills for a missing reference.
        if case == "missing":
            issued.pop()
        result.update(issued=len(issued), position=venue.position, held=venue.frozen)
        with process(target, "successor") as new:
            send(new, "AUTH", 1, 42, 43, seq, barrier, len(issued), *issued, 0,
                 len(venue.trades), "NONE")
            venue.query(new, case)
            if case in ("cash", "missing"):
                reason = "MISMATCH" if case == "cash" else "INCOMPLETE"
                expect(new, "BLOCKED", reason)
                send(end, "SKIP")
                facts = 4
                expect(end, "CLOSED", venue.position, venue.frozen, facts)
                result.update(result=reason, new_order=None, fresh=None)
            elif case in ("changed", "lost_grant"):
                expect(new, "READY", venue.position, venue.frozen)
                send(end, "ACTIVATE")
                if case == "changed":
                    expect(end, "REQUERY")
                    venue.fill(second, 1, 98)
                    reason, status, facts = "REQUERY", "CUT_CHANGED", 5
                else:
                    # Only the test supervisor observes this status. Never
                    # deliver ACTIVE or a fresh quote to the new actor.
                    expect(end, "UNCONFIRMED")
                    reason, status, facts = "UNKNOWN", "NO_GRANT", 4
                send(new, reason)
                expect(new, "ISOLATED", status)
                resume(old, old_pipe, result)
                expect(end, "FENCED", 2)
                expect(end, "CLOSED", venue.position, venue.frozen, facts)
                result.update(result=reason, new_order=None, fresh=None)
            else:
                expect(new, "READY", venue.position, venue.frozen)
                send(end, "ACTIVATE")
                expect(end, "ACTIVE", 43)
                if case == "late":
                    resume(old, old_pipe, result)
                if case in ("queued", "late"):
                    expect(end, "FENCED", 2)
                send(new, "ACTIVE")
                fresh = command(new, 6, 907, 3)
                relay(new_pipe, fresh)
                expect(end, "ACCEPTED", 907)
                ref = buy(venue, fresh)
                check(ref == "100000000325", ref)
                if case == "after":
                    resume(old, old_pipe, result)
                    expect(end, "FENCED", 2)
                venue.fill(ref, 4, 99)
                send(end, "TRADE", venue.trades[-1][2])
                expect(end, "TRADED", int.from_bytes(venue.trades[-1][2].encode("ascii"), "big"))
                facts = 7 if case == "late" else 6
                expect(end, "CLOSED", venue.position, venue.frozen, facts)
                send(new, "FILL", ref, 4, 99, venue.trades[-1][2])
                venue.query(new, "complete")
                identity = venue.trades[-1][2]
                expect(new, "VERIFIED", identity, facts)
                result.update(reopened=True, trade_id=identity)
                expect(new, "ACK", venue.position, venue.frozen, facts)
                result.update(result="ACK", new_quote=int(fresh[2]), new_order=int(fresh[9]), fresh=ref)

        check(old.poll() is None, "old sender died before STOP")
        send(old, "STOP")
        expect(old, "STOPPED")
        result.update(fenced=2, final=venue.position, reserved=venue.frozen, facts=facts)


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
        for trial in range(args.rounds):
            cases = ("before", "queued", "after", "late")
            if trial == 0:
                cases += ("cash", "missing", "changed", "lost_grant")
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
