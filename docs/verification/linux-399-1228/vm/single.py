"""Run from repo root with per-host executable wrappers, no live connections."""
import contextlib
import itertools
import json
from pathlib import Path
import signal
import sys
import time


sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tests"))
import counter_host_loss_v1_test as host
import counter_live_takeover_v1_test as live


def observe(child):
    row = receive(child)
    if row[0] in {"LIVE", "UNWRITTEN", "SYNCED", "PING", "PONG", "SUSPECT"}:
        events.append([row[0], (time.monotonic_ns() - start) // 1000])
    return row


receive = host.receive
host.receive = live.receive = observe


class Channel:
    def __init__(self, child, prefix):
        self.child, self.prefix = child, prefix

    def write(self, data):
        self.child.stdin.write(self.prefix + data.decode("ascii"))
        self.child.stdin.flush()
        return len(data)


@contextlib.contextmanager
def channels(program, case):
    with host.process(program, case) as child:
        yield child, Channel(child, "0"), Channel(child, "1")


host.channels = channels
signal.signal(signal.SIGALRM, host.expired)
root = Path(sys.argv[1])
for a, b, c in itertools.permutations(range(3)):
    signal.alarm(45)
    events = []
    start = time.monotonic_ns()
    row = host.run(root / f"actor{a}", root / f"actor{b}", root / f"broker{c}",
                   root / f"live{a}", "loss", False)
    signal.alarm(0)
    print(json.dumps(dict(old=a, standby=b, receiver=c, observed_us=events, **row)), flush=True)
