"""Restart a local lease receiver after the durable witness reply is lost."""
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib

from check_receiver_relocation import Witnesses, confirm


def exchange(binary, root, mode, anchor=None):
    with subprocess.Popen([binary, "--restart-witness", mode], cwd=root,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
        if anchor:
            child.stdin.write(b" ".join(anchor) + b"\n")
            child.stdin.flush()
        request = child.stdout.readline(256)
        fields = request.split()
        assert len(fields) == 10 and fields[:2] == [b"grant", b"777"]
        assert fields[4] == b"55" and fields[7] == b"0"
        journal = Witnesses(str(root / "witness"))
        files = [root / "witness" / name for name in ("terms", "retained")]
        frame = request + b"%08x\n" % (zlib.crc32(request) & 0xffffffff)
        if mode == "lost":
            assert fields[5:7] == [b"1", b"51"] and fields[8:] == [b"104", b"0"]
            assert confirm(journal, request, "--create") == b"committed " + request[6:]
            assert all(file.read_bytes() == frame for file in files)
            reply = b""  # Close the pipe after the commit without delivering it.
        else:
            assert fields[2:4] == anchor and fields[5:7] == [b"2", b"52"]
            assert fields[8:] == [b"103" if mode == "rollback" else b"104", b"105"]
            before = files[0].read_bytes()
            assert before and before == files[1].read_bytes()
            reply = confirm(journal, request)
            if mode == "rollback":
                assert not reply
                assert all(file.read_bytes() == before for file in files)
            else:
                assert reply == b"committed " + request[6:]
                assert all(file.read_bytes() == before + frame for file in files)
                if mode == "wrong-owner":
                    wrong = reply.split()
                    wrong[6] = b"53"
                    reply = b" ".join(wrong) + b"\n"
        output, _ = child.communicate(reply, timeout=10)
        assert child.returncode == 0 and not output, mode
        return fields[2:4]


if __name__ == "__main__":
    if not __debug__ or len(sys.argv) != 2:
        sys.exit("expected leased counter test binary, without -O")
    for scenario in ("rollback", "wrong-owner", "stale", "fresh"):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "witness").mkdir()
            executable = Path(sys.argv[1]).resolve(strict=True)
            original = exchange(executable, path, "lost")
            exchange(executable, path, scenario, original)
            print("witness restart:", scenario, "passed")
