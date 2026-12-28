"""Simultaneous loss of two independent, disposable Linux guests."""
from contextlib import contextmanager
import itertools
import json
from pathlib import Path
import signal
import subprocess as sp
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tools"))
from check_receiver_relocation import Witnesses, confirm, grant


@contextmanager
def child(*args):
    with sp.Popen(args, stdin=sp.PIPE, stdout=sp.PIPE) as proc:
        try:
            yield proc
            assert proc.wait(timeout=5) == 0 and not proc.stdout.read(1)
        finally:
            if proc.poll() is None:
                proc.kill()


def send(p, row):
    p.stdin.write(row)
    p.stdin.flush()


def run(base, archive, name, a, b, c, slot):
    # A fresh external query and a persistent, independent 2/2 witness
    # namespace for this experiment. Never create it again on a retry.
    path = archive / f"{a}{b}{c}"
    path.mkdir(mode=0o700)
    witness = Witnesses(str(path), (base / f"{name}{slot}{c}",))
    with child(base / f"issuer{a}") as owner, child(base / f"origin{b}") as receiver:
        length = int(receiver.stdout.readline(20))
        assert 0 < length < 1048576
        binding = receiver.stdout.read(length)
        assert len(binding) == length
        old = grant(receiver, witness, 1)
        rows = []
        for src, dst in [(owner, receiver), (receiver, owner)] * 2:
            fact = src.stdout.readline(512)
            assert fact.startswith(b"FACT ") and len(fact.split()) == 25, (a, b, c, len(rows), fact)
            send(dst, fact)
            rows.append(fact)
        rows.append(owner.stdout.readline(64))
        assert rows[-1] == b"ISSUER 70 4 4\n"
        assert receiver.stdout.readline(32) == b"live\n"
        # Separate query cache outside the two failed guests. No sender waits
        # on disk, and a missing record or divergent cut must prevent restart.
        retained = binding + b"".join(rows)
        (path / "query").write_bytes(retained)
        replica = base / f"{name}cache{slot}{c}"
        saved = sp.check_output([replica, "store"], input=old+retained, timeout=5)
        assert saved == old+retained
        cmd = [base / f"new{c}", "--vm-arrive"]
        bad = sp.run(cmd, input=binding + b"".join(rows[1:]), stdout=sp.PIPE, timeout=5)
        assert bad.returncode == 2 and not bad.stdout
        altered = rows.copy()
        altered[1] = altered[1].removesuffix(b" 99\n") + b" 98\n"
        bad = sp.run(cmd, input=binding + b"".join(altered), stdout=sp.PIPE, timeout=5)
        assert bad.returncode == 2 and not bad.stdout
        start = time.monotonic_ns()
        for source in (owner, receiver):
            send(source, b"DROP_GUEST\n")
        for source in (owner, receiver):
            assert source.stdout.readline(64) == b"GUEST_OFF\n"
            assert source.wait(timeout=5) == 0
        off = time.monotonic_ns() - start
    # Death, not disconnection, permits withdrawal of this exact grant.
    assert confirm(witness, old, "--fence") == old.replace(b"grant", b"fenced")
    fenced = time.monotonic_ns() - start
    recovered = sp.check_output([replica, "read"], timeout=5)
    if recovered != old + (path / "query").read_bytes():
        raise RuntimeError("surviving evidence differs, no new authority")
    with child(*cmd) as successor:
        send(successor, recovered[len(old):])
        grant(successor, witness, 2, old)
        # The protective cancel has been acknowledged before term 3.
        grant(successor, witness, 3)
        assert successor.stdout.readline(128) == b"RECEIVED 100000000141\n"
        accepted = time.monotonic_ns() - start
        assert successor.stdout.readline(128) == b"VERIFIED 8 8 0\n"
        checked = time.monotonic_ns() - start
    assert off <= fenced <= accepted <= checked
    return dict(issuer=a, receiver=b, replacement=c, both_off_ns=off, fenced_ns=fenced,
                fault_to_accept_ns=accepted, verified_ns=checked, retained=len(rows)-1,
                verified=8, final_position=8, final_hold=0, terms=[1, 2, 3],
                missing_record_blocked=True, changed_fill_blocked=True, survivor_readback=True)


def expired(*_):
    raise TimeoutError("two-guest experiment stalled")


if __name__ == "__main__":
    if not __debug__:
        sys.exit("assertions required")
    signal.signal(signal.SIGALRM, expired)
    base, name = Path(sys.argv[1]), sys.argv[2]
    archive = base / (name + "-evidence")
    archive.mkdir(mode=0o700)
    for index, (a, b, c) in enumerate(itertools.permutations(range(3))):
        signal.alarm(50)
        sample = run(base, archive, name, a, b, c, "a" if a < b else "b")
        signal.alarm(0)
        print(json.dumps(sample), flush=True)
