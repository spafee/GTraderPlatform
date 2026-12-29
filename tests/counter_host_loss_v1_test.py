"""Recover on a different sender without waiting for any response from the old host."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import threading
import time

from counter_live_takeover_v1_test import (
    channels, check, command, expect, expired, process, receive, relay, resume, send, snapshot,
)


@contextlib.contextmanager
def source(program, kill, loopback=False):
    if not kill:
        args = (program, "live")
        if loopback:
            peer = Path(__file__).resolve().parents[1] / "tools" / "offline_partition_peer.py"
            args = (sys.executable, "-B", peer, "--loopback", program)
        with process(*args) as actor:
            yield actor
        return
    with subprocess.Popen([program, "live"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as actor:
        try:
            yield actor
        finally:
            if actor.poll() is None:
                actor.kill()


def observe_shutdown(old, guest, evidence):
    # Separate management observer. Its result is never passed to the
    # heartbeat detector, broker, standby or any recovery decision.
    if guest:
        expect(old, "GUEST_OFF")
    else:
        check(old.wait(timeout=10) == -signal.SIGKILL, "sender did not die by SIGKILL")
    evidence.append(time.monotonic_ns())


LOSS_CASES = {"loss_corrupt", "loss", "fresh_disk", "zero_prefix", "zero_loss_no_proof"}
HEARTBEAT_NS = 300_000_000


def observe_probe_loss(old, standby, link, start):
    # Use the same coordinator clock as detection. The standby starts its
    # timer after the last PONG, so start + HEARTBEAT_NS is a conservative
    # deadline even if a guest or the relay is descheduled.
    send(old, "PING", 4)
    remaining = start + HEARTBEAT_NS - time.monotonic_ns()
    check(remaining > 0, "fourth probe sent too late to establish loss")
    ready, _, _ = select.select([old.stdout, standby.stdout], [], [], remaining / 1e9)
    check(ready == [old.stdout], "loss not observed before standby timeout")
    expect(old, "DROPPED", 4, link)
    elapsed = time.monotonic_ns() - start
    check(0 < elapsed < HEARTBEAT_NS, "late heartbeat loss evidence")
    return elapsed


def verify_shutdown(monitor, evidence, start, suspect, result):
    monitor.join(timeout=5)
    check(len(evidence) == 1 and start <= evidence[0] <= suspect, evidence)
    result.update(off_us=(evidence[0] - start) // 1000)


def check_rto(elapsed_ns, detail, enforce):
    within_budget = elapsed_ns <= 10_000_000_000
    if enforce:
        check(within_budget, ("RTO exceeded", elapsed_ns, detail))
    return within_budget


def run(old_program, new_program, broker, guest, case, enforce, *,
        partition_peer=None, probe_loopback=False):
    no_receipt = case.startswith("zero_")
    loss = case in LOSS_CASES
    blocked = case in ("rollback", "corrupt", "loss_corrupt")
    control = "host_loss" if loss else "host_partition"
    # Use the same final receiver modes with and without an archived prefix.
    if blocked:
        control = "host_prefix"
    elif case in ("no_proof", "zero_loss_no_proof"):
        control = "no_proof"
    elif no_receipt and case not in ("zero_partition", "zero_prefix"):
        control = case.removeprefix("zero_")
    standby = case if blocked or case == "fresh_disk" else "standby"
    if case == "loss_corrupt":
        standby = "corrupt"
    if no_receipt:
        standby = "zero_prefix"
    result = dict(case=case, fault="guest_off" if guest else "kill" if loss else "partition")
    # Remote matrix drivers have their own fault transport and observations.
    # The CLI exercises the UDP relay with and without a confirmed local prefix.
    partition = case in ("partition", "zero_partition")
    netem = partition and partition_peer is not None
    loopback = partition and not netem and probe_loopback
    if netem:
        old_program = partition_peer
        result["fault"] = "heartbeat_netem"
    with channels(broker, control) as (end, old_pipe, new_pipe), \
            source(guest or old_program, loss and not guest, loopback) as old, \
            process(new_program, standby) as new:
        first = command(old, 1, 902, 1)
        relay(old_pipe, first)
        relay(old_pipe, command(old, 3, 903, 2))
        live = receive(end)
        check(live == ["LIVE", "4", "4", "T1"], live)
        # An independent writer sees one actual outbound request. It closes
        # and re-reads its file before confirming. The second request and
        # all reports are absent from this durable prefix.
        # The journal keeps only the normalized request. The volatile
        # delivery clock belongs to the live receiver and cannot be replayed.
        if no_receipt:
            expect(new, "UNWRITTEN")
        else:
            send(new, *first[:first.index("CLOCK")])
            expect(new, "SYNCED", 1, "100000000000")
        del first
        send(old, "CONFIRMED", live[-1])
        expect(old, "LIVE", 4, 104)
        if case == "partition":
            # Queue these on the old connection. The broker processes
            # them only after the replacement has acknowledged its write.
            resume(old, old_pipe, result)

        send(new, "ARM")
        for token in (1, 2, 3):
            expect(new, "PING", token)
            send(old, "PING", token)
            pong = receive(old)
            check(pong == ["PONG", str(token)], pong)
            if token < 3:
                send(new, *pong)

        # Time the fault, not the moment the standby notices it. Forward
        # the final already-received heartbeat. The next one cannot cross.
        evidence = []
        start = time.monotonic_ns()
        if loss:
            if guest:
                send(old, "DROP_GUEST")
            else:
                old.kill()
            monitor = threading.Thread(target=observe_shutdown, args=(old, guest, evidence))
            monitor.start()
        send(new, *pong)
        expect(new, "PING", 4)
        if loopback or netem:
            link = "netem" if netem else "loopback_relay"
            drop = observe_probe_loss(old, new, link, start)
            result.update(heartbeat_link=link, dropped_ping=4, drop_observed_ns=drop)
        # Only the standby times out. Never forward diagnostic evidence to it.
        detected = receive(new)
        check(detected[0] == "SUSPECT" and int(detected[1]) >= 300, detected)
        suspect = time.monotonic_ns()
        check(suspect - start >= HEARTBEAT_NS, "premature timeout")
        result.update(detect_us=(suspect - start) // 1000, confirmed_prefix=int(not no_receipt))
        send(end, "REVOKE", 5, 105)
        proof = receive(end)
        if control == "no_proof":
            check(proof == ["NO_PROOF"], proof)
            send(new, *proof)
            expect(new, "BLOCKED", "NO_PROOF")
            if loss:
                verify_shutdown(monitor, evidence, start, suspect, result)
            else:
                check(old.poll() is None, "old sender exited before isolation check")
                send(old, "STOP")
                expect(old, "STOPPED")
            result.update(result="NO_PROOF", fresh=None)
            return result
        check(proof == ["FROZEN", "42", "43", "5", "105", "108", "204", "2", "1",
                        "1", "1", "1"], proof)
        revoked = time.monotonic_ns()
        if control == "missing_clock":
            proof[5] = "0"
        send(new, *proof)
        query = snapshot(end, "QUERY", 4, 4, 4)
        queried = time.monotonic_ns()
        if control == "cash":
            query[-5] = str(int(query[-5]) + 1)
        elif control == "reference":
            query[query.index("100000000129")] = "100000000193"
        send(new, *query)
        if blocked or control in ("missing_clock", "cash"):
            if not blocked:
                resume(old, old_pipe, result)
                expect(end, "FENCED", 2)
            reason = {"missing_clock": "INCOMPLETE", "cash": "MISMATCH"}.get(control, "PREFIX")
            expect(new, "BLOCKED", reason)
            send(end, "SKIP")
            expect(end, "CLOSED", 4, 4, 4)
            result.update(result="BLOCKED", reason=reason, fresh=None, held=4, facts=4,
                          stale_rejected=0 if blocked else 2)
        elif control in ("lost_grant", "changed", "reference"):
            receipt = receive(new)
            check(receipt[:3] == ["READY", "4", "4"], receipt)
            send(end, *receipt)
            lost = control == "lost_grant"
            expect(end, "UNCONFIRMED" if lost else "REQUERY")
            send(new, "UNKNOWN" if lost else "REQUERY")
            expect(new, "ISOLATED", "NO_GRANT" if lost else "CUT_CHANGED")
            resume(old, old_pipe, result)
            expect(end, "FENCED", 2)
            late = int(control == "changed")
            expect(end, "CLOSED", 4 + late, 4 - late, 4 + late)
            result.update(result="UNKNOWN" if lost else "REQUERY", fresh=None, stale_rejected=2,
                          position=4 + late, held=4 - late, facts=4 + late)
        else:
            receipt = receive(new)
            check(receipt[:3] == ["READY", "4", "4"], receipt)
            reconciled = time.monotonic_ns()
            send(end, *receipt)
            expect(end, "ACTIVE", 43)
            granted = time.monotonic_ns()
            result.update(grant_us=(granted - start) // 1000)
            send(new, "ACTIVE")
            relay(new_pipe, command(new, 6, 907, 3))
            expect(end, "ACCEPTED", 907, "100000000325")
            accepted = time.monotonic_ns()
            phases = dict(detection=suspect - start, revoke=revoked - suspect,
                          query=queried - revoked, rebuild_and_reconcile=reconciled - queried,
                          grant=granted - reconciled, first_accept=accepted - granted)
            check(min(phases.values()) >= 0 and sum(phases.values()) == accepted - start, phases)
            result["accept_rto_met"] = check_rto(accepted - start, phases, enforce)
            result.update(accepted_us=(accepted - start) // 1000, fault_to_accept_ns=accepted - start,
                          phase_ns=phases)
            fill = receive(end)
            check(fill == ["FILL", "100000000325", "4", "99", "T2"], fill)
            send(new, *fill)
            durable = receive(new)
            check(durable == ["DURABLE", "43", "907", "T2", "6"], durable)
            result.update(durable_us=(time.monotonic_ns() - start) // 1000)
            if case == "zero_partition":
                # The isolated old process originates a new submit and
                # cancel after the successor already received a fill.
                resume(old, old_pipe, result)
            send(end, *durable)
            if not loss:
                expect(end, "FENCED", 2)
            expect(end, "UNIQUE", 43, 907, "T2", 6)
            elapsed = time.monotonic_ns() - start
            result["ack_rto_met"] = check_rto(elapsed, "ack", enforce)
            # The same sender, receiver and writer must still be usable.
            # A fresh protective cancel uses its own ID, never the stale 91.
            send(new, "PROTECT")
            relay(new_pipe, command(new, 3, 903, 2, cancel=92))
            cancelled = receive(end)
            check(cancelled == ["CANCELLED", "92", "4"], cancelled)
            send(new, *cancelled)
            expect(new, "PROTECTED", 92, 4, 8)
            result.update(protected_us=(time.monotonic_ns() - start) // 1000)
            send(end, "RETIRE")
            send(new, "RETIRE")
            final = receive(end)
            check(final[:14] == ["CLOSED", "8", "0", "8", "SEALED", "43", "205", "3",
                                 "2", "1", "1", "1", "CUT", "205"], final)
            send(new, *final[4:])
            readback = receive(new)
            check(readback[0] == "READBACK", readback)
            send(end, *readback)
            expect(end, "MATCH")
            send(new, "MATCH")
            expect(new, "VERIFIED", "T2", 8)
            expect(new, "ACK", 8, 0, 8)
            result.update(result="ACK", rto_ns=elapsed, fresh="100000000325",
                          recovered=4 if no_receipt else 3, local_at_start=int(not (case == "fresh_disk" or no_receipt)),
                          reconstructed_from_receiver=4 if no_receipt else 3,
                          new_facts=4, verified=8, stale_rejected=0 if loss else 2,
                          late_hold=4, final_hold=0)
        if loss:
            verify_shutdown(monitor, evidence, start, suspect, result)
        else:
            check(old.poll() is None, "isolated sender exited")
            if loopback or netem:
                # The same actor still replies after the receiver has rejected
                # its old submit and cancel and verified the successor's readback.
                send(old, "PING", 5)
                expect(old, "PONG", 5)
                result.update(reconnected_pong=5)
            send(old, "STOP")
            expect(old, "STOPPED")
    return result


def check_readiness(actor):
    # A heartbeat can arrive after the standby has switched to waiting for
    # revocation proof. Never skip a stale reply to find a later grant.
    for prefix, late in (("", "PONG 1"), ("PO", "NG 1")):
        with process(actor, "zero_prefix") as child:
            expect(child, "UNWRITTEN")
            send(child, "ARM")
            expect(child, "PING", 1)
            child.stdin.write(prefix)
            child.stdin.flush()
            reply = receive(child)
            check(reply[0] == "SUSPECT" and int(reply[1]) >= 300, reply)
            child.stdin.write(late + "\nFROZEN\n")
            child.stdin.flush()
            expect(child, "BLOCKED", "NO_PROOF")
    with process(actor, "zero_prefix") as child:
        expect(child, "UNWRITTEN")
        send(child, "INVALID")
        expect(child, "BLOCKED", "UNARMED")
    with process(actor, "zero_prefix") as child:
        expect(child, "UNWRITTEN")
        # Exceed the normal deadline before attaching the control channel.
        check(not select.select([child.stdout], [], [], 0.5)[0], "premature challenge")
        send(child, "ARM")
        expect(child, "PING", 1)
        send(child, "PONG", 1)
        expect(child, "PING", 2)
        child.stdin.write("PO")
        child.stdin.flush()
        reply = receive(child)
        check(reply[0] == "SUSPECT" and int(reply[1]) >= 300, reply)
        send(child, "NO_PROOF")
        expect(child, "BLOCKED", "NO_PROOF")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("actor", type=Path)
    parser.add_argument("broker", type=Path)
    parser.add_argument("--peer", type=Path)
    parser.add_argument("--guest", type=Path, help="disposable guest launcher for the first host")
    parser.add_argument("--peer-guest", type=Path)
    parser.add_argument("--partition-peer", type=Path,
                        help="launcher for tools/offline_partition_peer.py in the first Linux guest")
    parser.add_argument("--rounds", type=int, default=1)
    args = parser.parse_args()
    if args.rounds < 1 or (args.peer and not (args.guest and args.peer_guest)):
        parser.error("positive rounds and both guest launchers required for a two-host run")
    policy = os.environ.get("GTRADER_ENFORCE_PERFORMANCE", "0")
    if policy not in ("0", "1"):
        parser.error("GTRADER_ENFORCE_PERFORMANCE must be 0 or 1")
    enforce = policy == "1"
    signal.signal(signal.SIGALRM, expired)
    signal.alarm(15)
    check_readiness(args.actor.resolve(strict=True))
    signal.alarm(0)
    actors = [(args.actor.resolve(strict=True), args.guest)]
    if args.peer:
        actors.append((args.peer.resolve(strict=True), args.peer_guest))
    for direction, (program, guest) in enumerate(actors):
        target = actors[-1 - direction][0]
        for trial in range(args.rounds):
            cases = ("partition", "loss", "zero_partition")
            if trial == 0:
                cases += ("rollback", "corrupt", "no_proof", "fresh_disk", "zero_prefix",
                          "zero_no_proof", "zero_missing_clock", "zero_cash", "zero_reference",
                          "zero_changed", "zero_lost_grant", "zero_loss_no_proof")
            for case in cases:
                signal.alarm(45)
                try:
                    row = run(program, target, args.broker.resolve(strict=True),
                              guest if case in LOSS_CASES else None, case, enforce,
                              partition_peer=args.partition_peer if direction == 0 else None,
                              probe_loopback=args.peer is None)
                finally:
                    signal.alarm(0)
                print(json.dumps(dict(direction=direction, trial=trial, enforce_performance=enforce, **row)), flush=True)


if __name__ == "__main__":
    main()
