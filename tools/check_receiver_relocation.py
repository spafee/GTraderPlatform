"""Offline fixture commands plus optional peer witness commands, one per test.

Each peer starts in a fresh directory. A matching 2/2 reply is required
when configured. A split commit stops the run, never retries on one host.
"""
from pathlib import Path
from typing import NamedTuple
import shlex
import socket
import subprocess as sp
import sys
import tempfile

witness = Path(__file__).with_name("offline_receiver_witness.py").resolve()


class Witnesses(NamedTuple):
    directory: str
    peer: tuple = ()


def confirm(root, data, *flags):
    local = (sys.executable, "-B", str(witness))
    commands = (local, root.peer) if root.peer else (local,)
    replies = []
    for command in commands:
        result = sp.run([*command, *flags], cwd=root.directory,
                        input=data, stdout=sp.PIPE, timeout=5)
        if result.returncode not in (0, 1) or (result.returncode and result.stdout):
            raise RuntimeError("witness failure")
        replies.append((result.returncode, result.stdout))
    if len(set(replies)) != 1:
        raise RuntimeError("witness disagreement, no grant published")
    return replies[0][1]


def grant(child, root, term, old=b"", request=None):
    if request is None:
        request = child.stdout.readline(256)
    fields = request.split()
    assert len(fields) == 10 and fields[0] == b"grant" and int(fields[5]) == term
    flags = ["--create"] if term == 1 else ["--relocate"] if old else []
    if old:
        assert not confirm(root, request)
        wrong = old.split()
        wrong[6] = b"99"
        assert not confirm(root, b" ".join(wrong) + b"\n" + request, *flags)
    reply = confirm(root, old + request, *flags)
    assert reply == request.replace(b"grant", b"committed")
    assert not confirm(root, old + request, *flags)
    if old:
        stale = b" ".join(old.split()[:5] + [str(term + 1).encode(), b"99", b"70", b"170", b"174"])
        assert not confirm(root, stale + b"\n")
    child.stdin.write(reply)
    child.stdin.flush()
    return request


def run(root, origin, replacement):
    with sp.Popen(origin + ["--partition"], stdin=sp.PIPE, stdout=sp.PIPE) as first:
        length = int(first.stdout.readline(20))
        assert 0 < length < 1048576
        binding = first.stdout.read(length)
        assert len(binding) == length
        retired = grant(first, root, 1)
        assert first.stdout.readline(16) == b"live\n"
        wrong = bytes([binding[0] ^ 1]) + binding[1:]
        result = sp.run(replacement + ["--arrive"], input=wrong, stdout=sp.PIPE, timeout=15)
        assert result.returncode == 2 and not result.stdout
        with sp.Popen(replacement + ["--arrive"], stdin=sp.PIPE, stdout=sp.PIPE) as second:
            second.stdin.write(binding)
            second.stdin.flush()
            candidate = second.stdout.readline(256)
            assert candidate.startswith(b"grant ")
            # Suppress communication with the original receiver. Even an
            # exact old grant is insufficient while isolation is unknown.
            journal = Path(root.directory) / "terms"
            before = journal.read_bytes()
            for _ in range(3):
                assert not confirm(root, retired + candidate, "--relocate")
                assert first.poll() is None and second.poll() is None
                assert journal.read_bytes() == before
            first.stdin.write(b"stop\n")
            first.stdin.flush()
            assert first.wait(timeout=10) == 0
            # Controller has observed the kill. Drop the first isolation
            # response and restart the witness before the second attempt.
            assert not confirm(root, retired + candidate, "--relocate")
            expected = retired.replace(b"grant", b"fenced")
            assert confirm(root, retired, "--fence") == expected
            sealed = journal.read_bytes()
            assert confirm(root, retired, "--fence") == expected
            assert journal.read_bytes() == sealed
            grant(second, root, 2, retired, candidate)
            grant(second, root, 3)
            assert second.wait(timeout=10) == 0
    print("terms=3 verified=8")


def lost_reply(root, origin, replacement):
    """Drop the migration ACK after witness sync and before channel publication."""
    with sp.Popen(origin + ["--depart"], stdin=sp.PIPE, stdout=sp.PIPE) as first:
        size = int(first.stdout.readline(20))
        assert 0 < size < 1048576
        binding = first.stdout.read(size)
        assert len(binding) == size
        retired = grant(first, root, 1)
        assert first.wait(timeout=10) == 0
    assert confirm(root, retired, "--fence") == retired.replace(b"grant", b"fenced")
    # Cut just this control transport. The host and the SSH master stay up.
    tx, rx = socket.socketpair()
    with tx, rx, sp.Popen(replacement + ["--lost-grant"], stdin=rx, stdout=sp.PIPE) as second:
        rx.close()
        tx.sendall(binding)
        lost = second.stdout.readline(256)
        assert lost.startswith(b"grant ") and lost.split()[5] == b"2"
        assert confirm(root, retired + lost, "--relocate") == lost.replace(b"grant", b"committed")
        tx.shutdown(socket.SHUT_WR)
        assert second.stdout.readline(32) == b"isolated\n"
        assert second.wait(timeout=10) == 0
    assert not confirm(root, retired + lost, "--relocate")
    assert not confirm(root, retired, "--fence")
    with sp.Popen(origin + ["--rehome"], stdin=sp.PIPE, stdout=sp.PIPE) as third:
        third.stdin.write(binding)
        third.stdin.flush()
        candidate = third.stdout.readline(256)
        assert candidate.startswith(b"grant ")
        assert not confirm(root, lost + candidate, "--relocate")
        assert confirm(root, lost, "--fence") == lost.replace(b"grant", b"fenced")
        grant(third, root, 3, lost, candidate)
        grant(third, root, 4)
        assert third.wait(timeout=10) == 0
    print("lost_term=2 isolated=1 final_term=4 verified=8")


def local_peer(other):
    return (sys.executable, "-B", "-c",
            "import os,sys; os.chdir(sys.argv[1]); os.execv(sys.executable,"
            "[sys.executable, '-B'] + sys.argv[2:])", str(other), str(witness))


def check_split():
    with tempfile.TemporaryDirectory() as first, tempfile.TemporaryDirectory() as other:
        row = b"grant 777 1 2 55 1 51 0 100 0\n"
        # One site has already consumed the grant. The second site's
        # successful write cannot authorize the ambiguous first attempt.
        assert confirm(Witnesses(other), row, "--create")
        peer = local_peer(other)
        try:
            confirm(Witnesses(first, peer), row, "--create")
        except RuntimeError as exc:
            assert "disagreement" in str(exc)
        else:
            raise AssertionError("accepted a split reply")


if __name__ == "__main__":
    if not __debug__ or len(sys.argv) not in (3, 5):
        sys.exit("expected two receiver commands and optionally two peer commands, without -O")
    check_split()
    for index, test in enumerate((run, lost_reply)):
        peer = tuple(shlex.split(sys.argv[3 + index])) if len(sys.argv) == 5 else ()
        if len(sys.argv) == 5 and not peer:
            sys.exit("missing peer")
        with tempfile.TemporaryDirectory() as directory:
            test(Witnesses(directory, peer), shlex.split(sys.argv[1]), shlex.split(sys.argv[2]))
