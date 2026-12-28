"""Offline query retention on the survivor. Python 2.7 and 3. No grants."""
import os
import sys

limit = 2 ** 21
if sys.argv[1:] == ["store"]:
    data = getattr(sys.stdin, "buffer", sys.stdin).read(limit + 1)
    if not 0 < len(data) <= limit:
        sys.exit(2)
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW
    with os.fdopen(os.open("query", flags, 0o600), "wb") as out:
        out.write(data)
        out.flush()
        os.fsync(out.fileno())
    directory = os.open(".", os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(directory)
    finally:
        os.close(directory)
elif sys.argv[1:] != ["read"]:
    sys.exit(2)
with os.fdopen(os.open("query", os.O_RDONLY | os.O_NOFOLLOW), "rb") as stream:
    data = stream.read(limit+1)
    if not 0 < len(data) <= limit:
        sys.exit(3)
    getattr(sys.stdout, "buffer", sys.stdout).write(data)
