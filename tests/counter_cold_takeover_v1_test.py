"""An offline venue and issuer that outlive the old sender. No broker access."""
import argparse
import contextlib
import json
from pathlib import Path
import signal
import subprocess
import time


def check(value, detail):
    if not value:
        raise RuntimeError(detail)


def expired(*_):
    raise TimeoutError("offline test process failed to finish")


@contextlib.contextmanager
def process(program, mode):
    with subprocess.Popen([program, mode], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as child:
        signal.alarm(35)
        try:
            yield child
            child.stdin.close()
            check(child.wait(timeout=10) == 0 and not child.stdout.read(1), mode)
        finally:
            signal.alarm(0)
            if child.poll() is None:
                child.kill()


def receive(child):
    line = child.stdout.readline(512)
    check(line.endswith("\n"), ("missing reply", child.args, line))
    return line.split()


def send(child, *fields):
    print(*fields, file=child.stdin, flush=True)


class Venue:
    """The issuer's client list is never reconstructed from these orders."""
    def __init__(self, decimal=False):
        self.decimal = decimal
        self.orders = {}
        self.trades = []
        self.position = 0
        self.balance = 132
        self.available = self.balance
        self.frozen = 0

    def buy(self, row):
        kind, ref, size, price = row
        check(kind == "BUY" and ref not in self.orders and (size, price) == ("4", "100"), row)
        self.orders[ref] = ["EX" + str(len(self.orders) + 1), size, price, 0, int(size), "working"]
        self.available -= 11 * int(size)
        self.frozen += int(size)
        check(self.available >= 0, self.available)
        return ref

    def fill(self, ref, size, price):
        order = self.orders[ref]
        check(0 < size <= order[4] and price <= int(order[2]), order)
        order[3] += size
        order[4] -= size
        if not order[4]:
            order[5] = "filled"
        identity = "T" + str(len(self.trades) + 1)
        if self.decimal:
            identity = ("000000000", "0000000000", "000000128", "9999999999999999")[len(self.trades)]
        self.trades.append((order[0], ref, identity, size, price))
        self.position += size
        self.frozen -= size
        self.balance -= size

    def cancel(self, ref):
        order = self.orders[ref]
        self.available += 11 * order[4]
        self.frozen -= order[4]
        order[4:] = [0, "cancelled"]

    def query(self, child, case):
        cut = 205 if case == "complete" else 204
        send(child, "CUT", cut, cut, cut, 203 if case == "stale" else cut)
        for ref, order in reversed(list(self.orders.items())):
            send(child, "ORDER", ref, *order)
        trades = self.trades[:-1] if case == "lost_trade" else self.trades
        send(child, "TRADES", len(trades))
        for trade in reversed(trades):
            send(child, *trade)
        send(child, "POSITION", self.position, 10 * self.position, 10 * self.frozen)
        send(child, "FUNDS", self.balance, self.available + (case == "cash"),
             10 * self.position, 10 * self.frozen, self.frozen, 132 - self.balance)


def run(source, target, direction, trial, case, decimal=False):
    venue = Venue(decimal)
    denied = case in ("denied", "stale_denial")
    cancel = denied or case in ("cancelled", "pending", "no_denial")
    mode = "gap" if case == "missing" else ("cancel" if cancel else "submit")
    with process(source, mode) as old:
        tag, seq, barrier = receive(old)
        check((tag, seq, barrier) == ("QUOTE", "4", "104"), tag)
        first = venue.buy(receive(old))
        second = venue.buy(receive(old))
        if cancel:
            check(receive(old) == ["CANCEL", first], "cancel")
        tag, attempt, *issued = receive(old)
        check(tag == "ISSUE" and attempt == ("91" if cancel else "0"), attempt)
        check(issued == ([first] if mode == "gap" else [first, second]), issued)
        # A fill exists before the kill, but the sender never sees its report.
        venue.fill(first, 1, 99)
        start = time.monotonic_ns()
        send(old, "STOP")
        check(receive(old) == ["REAPED"], "no old-sender termination proof")
    # Complete a second execution after sender death. No replacement process
    # exists until the supervisor has exited and its stdout is closed.
    stopped = time.monotonic_ns()
    venue.fill(second, 1 + trial % 3, 98 + trial % 2)
    if case == "cancelled":
        venue.cancel(first)
    elif case != "pending":
        venue.fill(first, 3, 99)
    if case == "substitution":
        issued[1] = "100000000065"
    before = venue.position
    held = venue.frozen
    result = dict(direction=direction, trial=trial, case=case, stopped_us=(stopped-start)//1000,
                  position=before, held=held, issued=len(issued), executions=len(venue.trades))
    target_mode = "delayed" if case == "delayed" else "restore"
    # The independent issuer certifies the prior outcome at the requested
    # account cut. The consumer must not assign the query cut to this row.
    def certify(child, cut):
        send(child, "DENIAL", "sim", "account", "unit", "exchange", "contract", "cash",
             "USD", "futures", 20241128, cut, 1, attempt, 3, 7, first, venue.orders[first][0])

    with process(target, target_mode + ("_decimal" if decimal else "")) as new:
        if decimal:
            result["trade_id_rule"] = "Decimal9To16"
        send(new, "AUTH", int(case != "unfenced"), 42, 43, seq, barrier, 108,
             len(issued), *issued, attempt, len(venue.trades))
        if denied:
            certify(new, 204)
        else:
            send(new, "NONE")
        venue.query(new, case)
        response = receive(new)
        if denied or case in ("filled", "cancelled"):
            check(response == ["READY", str(before), str(held)], response)
            fresh = venue.buy(receive(new))
            check(fresh == "100000000260", fresh)
            result.update(fresh=fresh, fresh_us=(time.monotonic_ns()-start)//1000)
            venue.fill(fresh, 4, 99)
            send(new, "FILL", fresh, 4, 99, venue.trades[-1][2])
            if denied:
                certify(new, 204 if case == "stale_denial" else 205)
            venue.query(new, "complete")
            if case == "stale_denial":
                check(receive(new) == ["ISOLATED", "READBACK"], case)
                return
            # Two submits, working acknowledgement, trades, optional cancel
            # and confirmation, followed by one new submit and one fill.
            count = 5 + result["executions"] + int(cancel) + int(case == "cancelled")
            identity = venue.trades[-1][2]
            check(receive(new) == ["VERIFIED", identity, str(count)], case)
            result.update(reopened=True, trade_id=identity)
            reply = receive(new)
            check(reply == ["ACK", str(venue.position), str(held), str(count)], reply)
            result.update(ack_us=(time.monotonic_ns()-start)//1000, facts=count,
                          final=venue.position)
        elif case == "delayed":
            check(response == ["ISOLATED", "OLD_BOOK"], response)
            result.update(reason="OLD_BOOK")
        else:
            expected = "MISMATCH" if case == "cash" else "INCOMPLETE"
            check(response == ["BLOCKED", expected], (case, response))
            result.update(reason=expected)
    print(json.dumps(result), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("program", type=Path)
    parser.add_argument("--peer", type=Path, help="second executable or test launcher")
    parser.add_argument("--rounds", type=int, choices=range(1, 51), default=1)
    parser.add_argument("--decimal", action="store_true", help="issue the reversible decimal trade ID rule")
    args = parser.parse_args()
    signal.signal(signal.SIGALRM, expired)
    programs = [args.program.resolve(strict=True)]
    if args.peer:
        programs.append(args.peer.resolve(strict=True))
    for direction, source in enumerate(programs):
        target = programs[-1-direction]
        # Separate negative control, excluded from the timed sample set.
        run(source, target, direction, 0, "stale_denial", args.decimal)
        for case in ("missing", "substitution", "unfenced", "lost_trade", "cash",
                     "stale", "pending", "no_denial", "delayed"):
            run(source, target, direction, 0, case, args.decimal)
        for trial in range(args.rounds):
            for case in ("filled", "cancelled", "denied"):
                run(source, target, direction, trial, case, args.decimal)


if __name__ == "__main__":
    main()
