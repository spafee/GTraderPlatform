"""Offline Linux witness for one provisioned test anchor, one request per process.

Run in a private directory on the independent test host. Only the coordinator
can select --create for a new experiment. No archive I/O or order messages.
"""
from __future__ import print_function
import fcntl
import os
import sys
import zlib


def encode(row):
    return ("grant " + " ".join(map(str, row)) + "\n").encode("ascii")


def parse(line):
    row = tuple(map(int, line.split()[1:]))
    if (len(row) != 9 or any(x < 0 or x >= 2**64 for x in row)
            or not all(row[:6]) or not row[7] or line != encode(row)):
        raise ValueError("invalid grant")
    return row


def record(row, move=False, fence=False):
    data = (b"fence " if fence else b"move " if move else b"") + encode(row)
    return data + ("%08x\n" % (zlib.crc32(data) & 0xffffffff)).encode("ascii")


def follows(row, previous, move=False):
    if previous is None:
        return not move and row[4] == 1
    # Deployment generations, unlike device/inode pairs, are unique across
    # hosts. A relocation consumes a new generation and the next global term.
    identity = (row[0] == previous[0] and row[3] > previous[3] and
                row[5] != previous[5]) if move else row[:4] == previous[:4]
    return (identity and row[4] == previous[4] + 1
            and all(x >= y for x, y in zip(row[6:], previous[6:])))


def confirm(request, create, retired=None, fence=False):
    flags = os.O_RDWR | os.O_NOFOLLOW | os.O_APPEND
    if create:
        flags |= os.O_CREAT | os.O_EXCL
    # A complete shorter prefix still parses. Require an independently
    # retained copy as well. This detects one-file rollback, not joint
    # rollback of both files or destruction of the witness host.
    with os.fdopen(os.open("terms", flags, 0o600), "a+b") as journal, \
            os.fdopen(os.open("retained", flags, 0o600), "a+b") as retained:
        fcntl.flock(journal, fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(retained, fcntl.LOCK_EX | fcntl.LOCK_NB)
        journal.seek(0)
        retained.seek(0)
        prior = None
        fenced = False
        while True:
            line = journal.readline(256)
            if not line:
                if retained.read(1):
                    return False
                break
            moved = line.startswith(b"move ")
            sealed = line.startswith(b"fence ")
            row = parse(line[6:] if sealed else line[5:] if moved else line)
            frame = line + journal.readline(10)
            if frame != record(row, moved, sealed) or retained.read(len(frame)) != frame:
                return False
            if sealed:
                if fenced or row != prior:
                    return False
                fenced = True
            else:
                if moved != fenced or not follows(row, prior, moved):
                    return False
                prior, fenced = row, False
        move = retired is not None
        addition = b""
        if fence:
            # Trusted external isolation receipt for this exact grant.
            # A lost receipt reply can be retried, never a trading grant.
            if create or move or request != prior:
                return False
            if not fenced:
                addition = record(request, fence=True)
        else:
            if move != fenced or (move and (create or retired != prior)):
                return False
            if (prior is None) != create or not follows(request, prior, move):
                return False
            addition = record(request, move)
        # Any interrupted split write fails closed on the next open.
        for output in (journal, retained):
            if addition:
                output.write(addition)
            output.flush()
            os.fsync(output.fileno())
        directory = os.open(".", os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
        return True


if __name__ == "__main__":
    # Only the independent test coordinator selects --fence, AFTER
    # external isolation of the previous host. Never take it from a sender.
    if sys.argv[1:] not in ([], ["--create"], ["--relocate"], ["--fence"]):
        sys.exit(2)
    try:
        retired = (parse(sys.stdin.readline(256).encode("ascii"))
                   if sys.argv[1:] == ["--relocate"] else None)
        grant = parse(sys.stdin.readline(256).encode("ascii"))
        fence = sys.argv[1:] == ["--fence"]
        if not confirm(grant, sys.argv[1:] == ["--create"], retired, fence):
            sys.exit(1)
        print("fenced" if fence else "committed", *grant)
    except (ValueError, IOError, OSError):
        sys.exit(1)
