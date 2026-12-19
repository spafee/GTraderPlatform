"""Verify strategy attribution across sender death using only simulated venue queries."""
import argparse
import json
from pathlib import Path
import signal

from counter_cold_takeover_v1_test import Venue, check, expired, process, receive, send


def run(source, target, direction, case, trial=0):
    venue = Venue()
    with process(source, "strategy_source") as old:
        tag, receipt = receive(old)
        check(tag == "DIR" and bytes.fromhex(receipt).startswith(b"STR1"), tag)
        send(old, "INSTALLED")
        first = venue.buy(receive(old))
        second = venue.buy(receive(old))
        check((first, second) == ("100000000001", "100000000258"), (first, second))
        # A partial fill precedes the crash. No report reaches the old owner.
        venue.fill(first, 1, 99)
        send(old, "STOP")
        check(receive(old) == ["REAPED"], "old sender not reaped")

    # Both orders have identical price, quantity, working and filled lots.
    # Interleave fills and vary query order without changing their identities.
    for ref in (second, first, second):
        venue.fill(ref, 1, 99)
    if trial % 2:
        venue.orders = dict(reversed(list(venue.orders.items())))
        venue.trades.reverse()
    if case == "mislinked":
        sys_id, _, trade_id, lots, price = venue.trades[1]
        venue.trades[1] = (sys_id, first, trade_id, lots, price)

    result = dict(direction=direction, case=case, trial=trial)
    with process(target, "strategy_restore") as new:
        # Only aggregate coverage and the externally closed watermark here.
        # No per-order strategy, issued list, plan or trade mapping is sent.
        if case == "damaged_receipt":
            receipt = receipt[:-2] + "00"
        send(new, "DIR", "-" if case == "no_receipt" else receipt)
        candidate = {"no_directory": 0, "wrong_revision": 2, "wrong_instance": 3}.get(case, 1)
        send(new, "COVERAGE", candidate, int(case != "no_enumeration"),
             int(case != "partial_orders"), int(case != "partial_trades"), int(case != "inflight"),
             1, 42, 43, 4, 104, 2, 2, len(venue.trades), max(venue.orders))
        venue.query(new, case)
        response = receive(new)
        if case != "valid":
            reason = "MISMATCH" if case == "mislinked" else "INCOMPLETE"
            check(response == ["BLOCKED", reason], (case, response))
            result.update(reason=reason)
        else:
            check(response == ["QUERY_ONLY", "4", "4"], response)
            # Independent oracle in original send order, never in the query.
            expected = {first: [17, 202, 9], second: [11, 101, 4]}
            orders, trades = {}, {}
            for ref, row in reversed(list(venue.orders.items())):
                reply = receive(new)
                check(reply == ["ORDER", ref, row[0], *map(str, expected[ref])], reply)
                orders[ref] = list(map(int, reply[3:]))
            for sys_id, ref, trade_id, _, _ in reversed(venue.trades):
                reply = receive(new)
                check(reply == ["TRADE", trade_id, ref, sys_id, *map(str, expected[ref])], reply)
                trades[trade_id] = list(map(int, reply[4:]))
            check(len(orders) == 2 and len(trades) == 4, result)
            result.update(orders=orders, trades=trades, replayed=len(trades), query_only=True)
    print(json.dumps(result), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("program", type=Path)
    parser.add_argument("--peer", type=Path, help="second actor or test launcher")
    parser.add_argument("--rounds", type=int, choices=range(1, 51), default=1)
    args = parser.parse_args()
    signal.signal(signal.SIGALRM, expired)
    programs = [args.program.resolve(strict=True)]
    if args.peer:
        programs.append(args.peer.resolve(strict=True))
    for direction, source in enumerate(programs):
        target = programs[-1-direction]
        for case in ("no_directory", "no_receipt", "wrong_revision", "wrong_instance",
                     "damaged_receipt", "lost_trade", "mislinked", "no_enumeration",
                     "partial_orders", "partial_trades", "inflight"):
            run(source, target, direction, case)
        for trial in range(args.rounds):
            run(source, target, direction, "valid", trial)


if __name__ == "__main__":
    main()
