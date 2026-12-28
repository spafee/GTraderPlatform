"""Run from repo root with per-host executable wrappers, no live connections."""
import contextlib
import itertools
import json
from pathlib import Path
import signal
import sys
import time


sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tests"))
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
failed = False
if int(sys.argv[2]) < 1:
    sys.exit("positive rounds required")
for trial in range(int(sys.argv[2])):
    for a, b, c in itertools.permutations(range(3)):
        cases = ["partition", "loss", "zero_partition"]
        if not trial:
            cases += ["loss_corrupt", "rollback", "corrupt", "no_proof", "fresh_disk", "zero_prefix",
                      "zero_no_proof", "zero_missing_clock", "zero_cash", "zero_reference",
                      "zero_changed", "zero_lost_grant", "zero_loss_no_proof"]
        for case in cases:
            signal.alarm(45)
            drop = root / f"drop{a}" if case in host.LOSS_CASES else None
            events = []
            start = time.monotonic_ns()
            try:
                row = host.run(root / f"actor{a}", root / f"actor{b}", root / f"broker{c}",
                               drop, case, False)
            except (RuntimeError, TimeoutError, OSError) as exc:
                failed = True
                row = dict(case=case, result="FAILED", detail=str(exc).replace(str(root), "wrapper"))
            signal.alarm(0)
            if drop and row["result"] != "FAILED":
                row["fault"] = "sender_process_sigkill"
            print(json.dumps(dict(old=a, standby=b, receiver=c, trial=trial, observed_us=events, **row)), flush=True)
sys.exit(int(failed))
