"""Offline test. Fresh witness process for every request, including retries."""
from pathlib import Path
import subprocess
import sys
import tempfile

program = Path(__file__).with_name("offline_receiver_witness.py").resolve()


def request(root, row, create=False, retired=None, fence=False):
    cmd = [sys.executable, "-B", str(program)]
    if fence:
        cmd.append("--fence")
    if create:
        cmd.append("--create")
    if retired is not None:
        cmd.append("--relocate")
    child = subprocess.Popen(cmd, cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    if retired is not None:
        child.stdin.write(("grant " + " ".join(map(str, retired)) + "\n").encode())
    child.stdin.write(("grant " + " ".join(map(str, row)) + "\n").encode())
    child.stdin.close()
    return child


def result(child):
    try:
        status = child.wait(timeout=5)
        data = child.stdout.read()
        if status not in (0, 1) or (status and data):
            raise RuntimeError((status, data))
        return data
    finally:
        if child.poll() is None:
            child.kill()
            child.wait()
        child.stdout.close()


def check():
    with tempfile.TemporaryDirectory() as root:
        first = [777, 1, 2, 55, 1, 51, 0, 100, 0]
        second = [777, 1, 2, 55, 2, 52, 70, 170, 171]
        third = [777, 1, 2, 55, 3, 53, 70, 170, 174]
        assert not result(request(root, first))
        assert result(request(root, first, True)) == b"committed 777 1 2 55 1 51 0 100 0\n"
        assert not result(request(root, first, True))
        assert not result(request(root, third))
        rival = second.copy()
        rival[5] += 10
        attempts = [request(root, row) for row in (second, rival)]
        assert sum(bool(result(p)) for p in attempts) == 1
        for field in (0, 1, 2, 3, 4, 6, 7, 8):
            bad = third.copy()
            bad[field] = 1 if field != 1 else 2
            assert not result(request(root, bad))
        journal = Path(root) / "terms"
        prior = journal.read_bytes()
        for damaged in (prior[:-1], prior + b"grant ", prior.replace(b"777", b"778", 1)):
            journal.write_bytes(damaged)
            assert not result(request(root, third))
            assert journal.read_bytes() == damaged
        journal.write_bytes(prior)
        assert result(request(root, third))
        assert not result(request(root, third))
        replacement = [777, 9, 11, 56, 4, 54, 71, 172, 175]
        assert not result(request(root, replacement))
        assert not result(request(root, replacement, retired=second))
        assert not result(request(root, replacement, retired=third))
        assert not result(request(root, second, fence=True))
        assert result(request(root, third, fence=True)).startswith(b"fenced ")
        sealed = journal.read_bytes()
        retained = Path(root) / "retained"
        # Roll back to a complete, checksum-valid pre-fence history.
        # The old process must not be able to renew on that history.
        for target in (journal, retained):
            target.write_bytes(prior)
            assert not result(request(root, [777, 1, 2, 55, 4, 54, 71, 172, 175]))
            assert not result(request(root, third, fence=True))
            assert target.read_bytes() == prior
            target.write_bytes(sealed)
        assert result(request(root, third, fence=True))
        assert journal.read_bytes() == sealed
        assert not result(request(root, [777, 1, 2, 55, 4, 54, 71, 172, 175]))
        journal.write_bytes(sealed[:-1])
        assert not result(request(root, replacement, retired=third))
        journal.write_bytes(sealed)
        for field, value in ((0, 778), (3, 55), (4, 5), (5, 53), (6, 69), (7, 169), (8, 173)):
            bad = replacement.copy()
            bad[field] = value
            assert not result(request(root, bad, retired=third))
        assert result(request(root, replacement, retired=third))
        assert not result(request(root, replacement, retired=third))
        moved = journal.read_bytes()
        assert moved == retained.read_bytes()
        journal.write_bytes(sealed)
        rival = [777, 10, 12, 57, 4, 55, 71, 172, 175]
        assert not result(request(root, rival, retired=third))
        journal.write_bytes(moved)
        assert not result(request(root, third, fence=True))
        assert not result(request(root, [777, 1, 2, 55, 5, 55, 72, 173, 176]))
        assert result(request(root, [777, 9, 11, 56, 5, 55, 72, 173, 176]))


if __name__ == "__main__":
    if not __debug__:
        sys.exit("run without -O")
    check()
