"""Recover merged child orders and parent progress after killing a simulated sender."""
import argparse
import json
from pathlib import Path
import signal

from counter_cold_takeover_v1_test import Venue, check, expired, process, receive, send


DENIED = dict.fromkeys(("no_directory", "no_plan", "stripped_plan", "no_receipt", "damaged_receipt",
                        "wrong_revision", "wrong_assignment", "wrong_parent_count",
                        "missing_cancel", "lost_trade", "odd_stale_cut", "odd_other_plan"), "INCOMPLETE")
DENIED.update(dict.fromkeys(("mislinked", "wrong_route", "odd_no_proof", "odd_missing",
                            "odd_changed", "odd_duplicate", "odd_foreign",
                            "odd_full_ambiguous", "odd_partial_ambiguous"), "MISMATCH"))


def run(source, target, direction, dense, case, trial=0):
    venue = Venue()
    cancel = case in ("cancelled", "missing_cancel")
    odd = case.startswith("odd_")
    evidence = []
    mode = "dense_allocation" if dense else "allocation"
    with process(source, mode + "_source") as old:
        tag, directory = receive(old)
        layout = b"STP2" if dense else b"STP1"
        check(tag == "DIR" and bytes.fromhex(directory).startswith(layout), tag)
        # The plan receipt includes the account, complete strategy directory
        # and both child allocations. It exceeds the usual 512-byte reply.
        line = old.stdout.readline(8192)
        check(line.endswith("\n"), "missing parent plan")
        tag, plan = line.split()
        check(tag == "PLAN" and bytes.fromhex(plan).startswith(b"CPB1"), tag)
        send(old, "INSTALLED_CANCEL" if cancel else "INSTALLED")
        first = venue.buy(receive(old))
        second = venue.buy(receive(old))
        expected_second = "100000000004" if dense else "100000000258"
        check((first, second) == ("100000000001", expected_second), (first, second))
        if cancel:
            check(receive(old) == ["CANCEL", first, "91"], "wrong cancellation")
        venue.fill(first, 1 if odd else 2, 99)
        if odd:
            # Independent decisions at execution time. The first odd lot
            # belongs to the second parent, regardless of query order.
            evidence.append((*venue.trades[-1], 7002, 1))
        send(old, "STOP")
        check(receive(old) == ["REAPED"], "sender not reaped")

    if cancel:
        venue.cancel(first)
    if case == "odd_last_split":
        # T1 has already used one lot from 7002. T2 must exhaust both remainders.
        venue.fill(first, 3, 99)
    elif case in ("odd_full", "odd_partial", "odd_full_ambiguous", "odd_partial_ambiguous"):
        venue.fill(first, 1, 99)
        venue.fill(first, 1, 99)
        if case in ("odd_full", "odd_full_ambiguous"):
            venue.fill(first, 1, 99)
        # The same external rows give either unique or ambiguous attribution.
        # In one case both retained allocations belong to 7002. In the
        # other each parent has consumed one lot and either could take T3.
        if case.endswith("_ambiguous"):
            evidence.append((*venue.trades[1], 7001, 1))
        else:
            evidence.append((*venue.trades[2], 7002, 1))
    elif odd:
        venue.fill(first, 1, 99)
        evidence.append((*venue.trades[-1], 7001, 1))
    elif case == "filled":
        venue.fill(first, 2, 99)
    venue.fill(second, 1, 99)
    venue.fill(second, 1, 99)
    trade_count = len(venue.trades)
    if case == "odd_full":
        venue.trades.append(venue.trades[1])
    elif case == "duplicate":
        venue.trades.append(venue.trades[0])
    elif case == "mislinked":
        sys_id, _, tid, lots, price = venue.trades[1]
        venue.trades[1] = (sys_id, first, tid, lots, price)
    elif case == "wrong_route":
        # Even a consistent rewrite to another valid strategy reference
        # disagrees with the pre-issued route for the first child slot.
        changed = "100000000000"
        venue.orders[changed] = venue.orders.pop(first)
        venue.trades[0] = ("EX1", changed, "T1", 2, 99)
    elif case == "odd_no_proof":
        evidence.clear()
    elif case == "odd_missing":
        evidence.pop()
    elif case == "odd_changed":
        evidence[0] = (*evidence[0][:4], 98, 7002, 1)
    elif case == "odd_duplicate":
        evidence.append(evidence[0])
    elif case == "odd_foreign":
        evidence[0] = (*evidence[0][:5], 7003, 1)
    if trial % 2:
        venue.orders = dict(reversed(list(venue.orders.items())))
        venue.trades.reverse()
        evidence.reverse()

    result = dict(direction=direction, case=case, trial=trial, dense=dense,
                  retained=[row[2] for row in evidence])
    with process(target, mode + "_restore") as new:
        send(new, "DIR", directory)
        send(new, "COVERAGE", int(case != "no_directory"), 1, 1, 1, 1,
             1, 42, 43, 4, 104, 2 + int(cancel), 2, trade_count, max(venue.orders))
        if case == "damaged_receipt":
            plan = plan[:-2] + f"{int(plan[-2:], 16) ^ 1:02x}"
        send(new, "PLAN", "-" if case in ("no_receipt", "stripped_plan") else plan)
        candidate = {"no_plan": 0, "stripped_plan": 0, "wrong_revision": 2, "wrong_assignment": 3}
        parents = {"stripped_plan": 0, "wrong_parent_count": 3}.get(case, 2)
        send(new, "PARENTS", candidate.get(case, 1), parents,
             first if cancel else 0, 91 if case == "cancelled" else 0, len(evidence))
        if evidence:
            batch_plan = plan
            if case == "odd_other_plan":
                batch_plan = plan[:-2] + f"{int(plan[-2:], 16) ^ 1:02x}"
            send(new, "SPLIT_PLAN", batch_plan)
            send(new, "SPLIT_CUT", 203 if case == "odd_stale_cut" else 204)
        for split in evidence:
            send(new, "SPLIT", *split)
        venue.query(new, case)
        response = receive(new)
        if case in DENIED:
            check(response == ["BLOCKED", DENIED[case]], (case, response))
            result.update(reason=response[1])
        else:
            check(response == ["QUERY_ONLY", str(venue.position), str(venue.frozen)], response)
            # Oracle kept by this test, never sent with a venue response.
            orders = {first: [7001, 2, 7002, 2], second: [7001, 4]}
            trades = {}
            for ref, row in reversed(list(venue.orders.items())):
                reply = receive(new)
                check(reply == ["ORDER", ref, row[0], *map(str, orders[ref])], reply)
            for sys_id, ref, tid, lots, _ in reversed(venue.trades):
                reply = receive(new)
                if ref == second:
                    shares = [7001, lots]
                elif case == "odd_last_split" and tid == "T2":
                    shares = [7001, 2, 7002, 1]
                elif odd:
                    shares = [7002 if tid in ("T1", "T3") else 7001, 1]
                else:
                    shares = [7001, 1, 7002, 1]
                check(reply == ["TRADE", tid, ref, sys_id, *map(str, shares)], reply)
                trades[tid] = shares
            full = case in ("filled", "odd_full", "odd_last_split")
            filled_a = 2 if full else 1
            filled_b = 2 if full or case == "odd_partial" else 1
            held_a = 0 if case == "cancelled" else 2 - filled_a
            held_b = 0 if case == "cancelled" else 2 - filled_b
            parents = {7001: [11, 101, 4, 8, 2 + filled_a, 2 + held_a, 4 - filled_a - held_a],
                       7002: [17, 202, 9, 3, filled_b, held_b, 3 - filled_b - held_b]}
            for parent, values in parents.items():
                reply = receive(new)
                check(reply == ["PARENT", str(parent), *map(str, values)], reply)
            check(len(trades) == trade_count, trades)
            result.update(orders=orders, trades=trades, parents=parents,
                          position=venue.position, held=venue.frozen,
                          replayed=len(venue.trades), query_only=True)
    print(json.dumps(result), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("program", type=Path)
    parser.add_argument("--peer", type=Path, help="second actor or test launcher")
    parser.add_argument("--dense", action="store_true", help="use the compact STP2 interval")
    parser.add_argument("--rounds", type=int, choices=range(1, 51), default=1)
    args = parser.parse_args()
    signal.signal(signal.SIGALRM, expired)
    programs = [args.program.resolve(strict=True)]
    if args.peer:
        programs.append(args.peer.resolve(strict=True))
    for direction, source in enumerate(programs):
        target = programs[-1-direction]
        for case in DENIED:
            run(source, target, direction, args.dense, case)
        for trial in range(args.rounds):
            for case in ("partial", "filled", "cancelled", "duplicate", "odd_proved",
                         "odd_full", "odd_partial", "odd_last_split"):
                run(source, target, direction, args.dense, case, trial)


if __name__ == "__main__":
    main()
