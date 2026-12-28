"""Private offline test directory only. Run with Python 2.7 or 3."""
import os
import signal
import subprocess
import sys

signal.alarm(40)
loader = ["./lib/ld-linux-x86-64.so.2", "--library-path", "./lib"]
if sys.argv[1] == "drop":
    # Only this supervisor can emit the exit acknowledgement.
    child = subprocess.Popen(loader + ["./actor", "live"], stdin=subprocess.PIPE)
    try:
        for line in iter(getattr(sys.stdin, "buffer", sys.stdin).readline, b""):
            if line == b"DROP_GUEST\n":
                child.kill()
                if child.wait() != -signal.SIGKILL:
                    sys.exit(2)
                os.write(1, b"GUEST_OFF\n")
                sys.exit(0)
            child.stdin.write(line)
            child.stdin.flush()
        sys.exit(3)
    finally:
        if child.poll() is None:
            child.kill()
            child.wait()

if sys.argv[1] != "broker":
    sys.exit(2)
pipes = [os.pipe(), os.pipe()]
readers = [p[0] for p in pipes]
for fd in readers:
    if hasattr(os, "set_inheritable"):
        os.set_inheritable(fd, True)
child = subprocess.Popen(loader + ["./broker", sys.argv[2]] + list(map(str, readers)),
                         stdin=subprocess.PIPE, close_fds=False)
for fd in readers:
    os.close(fd)
try:
    for line in iter(getattr(sys.stdin, "buffer", sys.stdin).readline, b""):
        if line == b"DROP_RECEIVER\n":
            child.kill()
            if child.wait() != -signal.SIGKILL:
                sys.exit(5)
            os.write(1, b"RECEIVER_OFF\n")
            sys.exit(0)
        if line[:1] in (b"0", b"1"):
            if os.write(pipes[int(line[:1])][1], line[1:]) != len(line)-1:
                sys.exit(4)
        else:
            child.stdin.write(line)
            child.stdin.flush()
    child.stdin.close()
    sys.exit(child.wait())
finally:
    if child.poll() is None:
        child.kill()
        child.wait()
