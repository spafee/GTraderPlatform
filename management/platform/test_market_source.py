"""Offline protocol/continuity checks. Usage: python3 test_market_source.py PATH_TO_BINARY."""

import select
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def exercise(binary, path, freeze=False):
    market, day = "SHFE", 20261102
    with subprocess.Popen(
        [binary, path, market, str(day)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True
    ) as proc:
        def send(op, index=0, token=3, name=market, expect="applied", next_day=None):
            current = day + index
            nxt = next_day or current + 1
            proc.stdin.write(f"{op} {name} {current} {nxt} {token}\n")
            proc.stdin.flush()
            assert select.select([proc.stdout], [], [], 12)[0], "no response"
            parts = proc.stdout.readline().split()
            success = expect in ("applied", "ready")
            extended = success and op in ("settle", "publish")
            assert len(parts) == (10 if extended else 9), parts
            assert parts[:5] == [
                "ok" if success else "error", op, market, str(current), str(token)
            ], parts
            assert parts[8] == expect, parts
            return parts

        def progress():
            before = send("status", token=0, expect="ready")
            for _ in range(6):
                time.sleep(0.35)  # no control traffic while the owner trades
                after = send("status", token=0, expect="ready")
                assert before[5] == after[5], (before, after)
                if int(after[6]) > int(before[6]):
                    return
            raise AssertionError((before, after))

        def verify(batch, first, cutoff):
            evidence = dict(pair.split("=") for pair in batch[9].split("|"))
            assert int(batch[7]) == int(evidence["cutoff"]) == cutoff
            lots = int(evidence["lots"])
            assert int(evidence["first"]) == first
            assert int(evidence["segments"]) == cutoff - first + 1
            assert lots >= cutoff - first + 1
            assert int(evidence["fee_cents"]) == 2 * lots
            assert int(evidence["margin_cents"]) == 100 * lots
            assert int(evidence["mark_ticks"]) == 99
            return lots

        try:
            progress()
            send("roll", expect="wrong_plan")
            send("cutoff", name="CME", expect="wrong_market")
            send("cutoff", next_day=day, expect="invalid")
            send("cutoff", next_day=20261131, expect="invalid")
            send("cutoff", token=0, expect="invalid")
            send("cutoff", token="03", expect="invalid")
            first = send("cutoff")
            through = int(first[7])
            send("cutoff", expect="duplicate")
            send("roll", token=4, expect="wrong_plan")
            send("settle", next_day=day+2, expect="wrong_prefix")
            send("publish", expect="not_ready")
            if freeze:
                # No reuse of a stale receipt directory and no blind retry.
                (path / "receipt-1").mkdir()
                send("settle", expect="frozen")
                send("settle", expect="duplicate")
                send("publish", expect="not_ready")
                send("roll")
                send("cutoff", 1)
                send("settle", 1, expect="wrong_prefix")
                progress()
                return

            draft = send("settle")
            total = verify(draft, through, through)
            send("publish", token=4, expect="wrong_prefix")
            progress()
            assert send("roll")[5] == str(day + 1)
            send("roll", expect="wrong_plan")
            cuts = [through]
            for i in (1, 2):
                cuts.append(int(send("cutoff", i)[7]))
                send("settle", i, expect="wrong_prefix")
                assert send("roll", i)[5] == str(day + i + 1)
            send("cutoff", 3, expect="capacity")
            progress()
            assert send("publish")[7:] == draft[7:]
            send("publish", expect="wrong_prefix")
            cuts.append(int(send("cutoff", 3)[7]))
            assert send("roll", 3)[5] == str(day + 4)
            # The single-segment first day has now been replaced by a full
            # two-segment prefix. All three pending days still have room.
            for i in (1, 2, 3):
                draft = send("settle", i)
                total += verify(draft, cuts[i-1] + 1, cuts[i])
                assert send("publish", i)[7:] == draft[7:]
            progress()
            # Publication may also precede the independently scheduled roll.
            end = int(send("cutoff", 4)[7])
            draft = send("settle", 4)
            total += verify(draft, cuts[-1] + 1, end)
            published = send("publish", 4)
            assert published[7:] == draft[7:] and int(published[6]) > total
            assert published[5] == str(day + 4)
            assert send("roll", 4)[5] == str(day + 5)
            progress()
        finally:
            proc.stdin.close()
            try:
                assert proc.wait(timeout=12) == 0
            except subprocess.TimeoutExpired:
                proc.kill()
                raise


def scope(binary, path, market):
    commands = "".join(f"{op} {market} 20261102 20261103 3\n" for op in ("cutoff", "settle"))
    result = subprocess.run([binary, path, market, "20261102"], input=commands,
                            capture_output=True, text=True, timeout=12, check=True)
    assert result.stdout.count("applied") == 2, result.stdout
    # The immutable sink header begins with the consumer, tenant and partition.
    return (path / "receipt-1" / "committed").read_bytes()[8:24]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        exercise(sys.argv[1], root / "market")
        exercise(sys.argv[1], root / "failed", freeze=True)
        assert scope(sys.argv[1], root / "one", "A-----------------------") != scope(
            sys.argv[1], root / "two", "A----------------------."
        )
        reused = subprocess.run(
            [sys.argv[1], root / "market", "SHFE", "20261102"],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=12
        )
        assert reused.returncode != 0 and b"new private directory" in reused.stderr
    print("market source checks passed")
