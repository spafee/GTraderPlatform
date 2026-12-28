"""Lose the actual offline sender and receiver together, leave the standby running."""
import itertools
import json
from pathlib import Path
import signal
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tests"))
from counter_live_takeover_v1_test import command, expect, process, send, expired, check


def run(root, a, b, c, prefix):
    with process(root / f"dual{c}", "host_loss") as end, \
            process(root / f"drop{a}", "live") as old, \
            process(root / f"actor{b}", "standby" if prefix else "zero_prefix") as new:
        first = command(old, 1, 902, 1)
        for row in (first, command(old, 3, 903, 2)):
            send(end, "0" + row[0], *row[1:])
        expect(end, "LIVE", 4, 4, "T1")
        if prefix:
            send(new, *first[:first.index("CLOCK")])
            expect(new, "SYNCED", 1, "100000000000")
        else:
            expect(new, "UNWRITTEN")
        send(old, "CONFIRMED", "T1")
        expect(old, "LIVE", 4, 104)
        send(new, "ARM")
        for token in range(1, 4):
            expect(new, "PING", token)
            send(old, "PING", token)
            expect(old, "PONG", token)
            if token != 3:
                send(new, "PONG", token)
        start = time.monotonic_ns()
        send(old, "DROP_GUEST")
        send(end, "DROP_RECEIVER")
        send(new, "PONG", 3)
        expect(new, "PING", 4)
        expect(old, "GUEST_OFF")
        expect(end, "RECEIVER_OFF")
        off = time.monotonic_ns() - start
        reply = new.stdout.readline(128).split()
        detected = time.monotonic_ns() - start
        check(reply[0] == "SUSPECT" and int(reply[1]) >= 300 and
              off < 300000000 <= detected, (reply, off, detected))
        # Neither dead process can provide a revoke proof. Fail closed.
        send(new, "NO_PROOF")
        expect(new, "BLOCKED", "NO_PROOF")
        return dict(old=a, standby=b, receiver=c, prefix=prefix, both_off_ns=off,
                    detected_ns=detected, blocked_ns=time.monotonic_ns()-start,
                    result="BLOCKED", fresh=None)


if __name__ == "__main__":
    signal.signal(signal.SIGALRM, expired)
    for placement in itertools.permutations(range(3)):
        for prefix in (0, 1):
            signal.alarm(35)
            result = run(Path(sys.argv[1]), *placement, prefix)
            signal.alarm(0)
            print(json.dumps(result), flush=True)
