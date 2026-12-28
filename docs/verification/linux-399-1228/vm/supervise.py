"""One private diskless guest. Only its supervisor can confirm termination."""
import os
import select
import signal
import subprocess
import sys
import time

role = sys.argv[1]
if role not in ("live", "standby", "origin", "issuer"):
    sys.exit(2)
vm = subprocess.Popen(["./boot", role], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                      bufsize=0, close_fds=True)
deadline = time.time() + 40
try:
    if not select.select([vm.stdout], [], [], 15)[0] or vm.stdout.readline() != b"BOOTED\n":
        raise RuntimeError("Linux guest failed to boot")
    control = os.fdopen(os.dup(0), "rb", 0)
    while time.time() < deadline:
        ready = select.select([0, vm.stdout], [], [], 1)[0]
        if vm.stdout in ready:
            chunk = os.read(vm.stdout.fileno(), 65536)
            if not chunk or os.write(1, chunk) != len(chunk):
                sys.exit(3)
        if 0 in ready:
            line = control.readline(4096)
            if line == b"DROP_GUEST\n":
                vm.kill()
                if vm.wait() != -signal.SIGKILL:
                    sys.exit(4)
                os.write(1, b"GUEST_OFF\n")
                sys.exit(0)
            if not line or not line.endswith(b"\n"):
                sys.exit(5)
            # A vintage virtual UART has a bounded receive FIFO. Avoid
            # burst writes while the TCG guest is descheduled.
            for i in range(0, len(line), 8):
                part = line[i:i+8]
                if os.write(vm.stdin.fileno(), part) != len(part):
                    sys.exit(6)
                if len(line) > 16:
                    time.sleep(.002)
    sys.exit(7)
finally:
    if vm.poll() is None:
        vm.kill()
        vm.wait()
