"""Linux offline sink for --daily-dynamic-replay. No ACK or trading authority."""
from __future__ import print_function
import errno
import os
import resource
import signal
import struct
import sys
import tempfile

ROW = struct.Struct("<23Q")


def check(stream, orders):
    submitted = reported = 0
    if len(stream) != 2 * orders * ROW.size:
        raise ValueError("short stream")
    for i in range(2 * orders):
        row = ROW.unpack_from(stream, i * ROW.size)
        if row[1] == 1:
            submitted += 1
            seq, source, kind = submitted, 0, 1
        else:
            reported += 1
            seq, source = reported, reported + 1
            kind = 2 if reported == orders else 3
        if (row[0] != i + 1 or row[1] != kind or row[6] != 901 + seq
                or row[16] != seq or row[17] != source
                or not 0 <= submitted - reported <= 16 or submitted > orders):
            raise ValueError("invalid sequence")
    if submitted != reported:
        raise ValueError("unbalanced")


def recover(path, data, committed):
    with open(path, "r+b") as sink:
        old = sink.read()
        # This experiment knows the last synced boundary independently.
        # Never infer it by rounding down the current file length.
        if (len(old) < committed or len(old) > len(data)
                or old != data[:len(old)]):
            raise ValueError("conflicting prefix")
        if old != data:
            sink.seek(committed)
            sink.truncate()
            sink.write(data[committed:])
        sink.flush()
        os.fsync(sink.fileno())
    with open(path, "rb") as sink:
        if sink.read() != data:
            raise ValueError("readback mismatch")


def run(orders, source, path, limited):
    total = 2 * orders * ROW.size
    committed = (orders // 2) * ROW.size
    first = source.read(committed + 17)
    if len(first) != committed + 17:
        raise ValueError("missing prefix")
    child = os.fork()
    if not child:
        try:
            with open(path, "wb") as sink:
                sink.write(first[:committed])
                sink.flush()
                os.fsync(sink.fileno())
                sink.write(first[committed:])
                sink.flush()
                if limited:
                    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
                    cap = len(first)
                    resource.setrlimit(resource.RLIMIT_FSIZE, (cap, cap))
                    try:
                        os.write(sink.fileno(), b"x")
                    except OSError as exc:
                        if exc.errno == errno.EFBIG:
                            os._exit(43)
                else:
                    os.kill(os.getpid(), signal.SIGKILL)
        finally:
            os._exit(1)
    status = os.waitpid(child, 0)[1]
    injected = (os.WIFEXITED(status) and os.WEXITSTATUS(status) == 43 if limited
                else os.WIFSIGNALED(status) and os.WTERMSIG(status) == signal.SIGKILL)
    if not injected:
        raise RuntimeError("injection failed")
    if os.stat(path).st_size != committed + 17:
        raise ValueError("missing torn tail")
    original = first + source.read(total - len(first))
    check(original, orders)
    replay = source.read(total)
    if original != replay or source.read(1):
        raise ValueError("retained slots changed")
    del original
    # Alter a non-sequence byte. Rejection must leave the torn file intact.
    changed = struct.pack("B", struct.unpack_from("B", replay, 80)[0] ^ 1)
    bad = replay[:80] + changed + replay[81:]
    try:
        recover(path, bad, committed)
    except ValueError:
        with open(path, "rb") as sink:
            if sink.read() != first:
                raise ValueError("prefix modified")
    else:
        raise ValueError("conflict accepted")
    del bad
    recover(path, replay, committed)
    recover(path, replay, total)
    print("verified=%d bytes=%d resumed_at=%d" % (orders * 2, total, committed),
          file=sys.stderr)


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[2:] not in ([], ["--file-limit"]):
        sys.exit(2)
    count = int(sys.argv[1])
    if not 4 <= count <= 40000:
        sys.exit(2)
    fd, name = tempfile.mkstemp(dir=".")
    os.close(fd)
    try:
        run(count, getattr(sys.stdin, "buffer", sys.stdin), name, len(sys.argv) == 3)
    finally:
        os.unlink(name)
