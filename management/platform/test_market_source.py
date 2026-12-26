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
        [binary, path, market, str(day), "--legacy-fixture"],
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
    result = subprocess.run([binary, path, market, "20261102", "--legacy-fixture"], input=commands,
                            capture_output=True, text=True, timeout=12, check=True)
    assert result.stdout.count("applied") == 2, result.stdout
    # The immutable sink header begins with the consumer, tenant and partition.
    return (path / "receipt-1" / "committed").read_bytes()[8:24]


def daily(binary, path, *, opening=100000000, closes=True):
    """Hold the first cut over two rolls. Verify repricing from its mark only."""
    day, market = 20261201, "CFFEX"
    prices = [17000, 17033, 16990, 16986, 17005]
    risk = [1000000, 1300000, 1500000, 2000000, 1700000]

    def snapshot(i, marked=False):
        rates = "700,240" if closes else "-,-"
        return (f"{121+i},001337,IF2701,CNY,2,2,1,300,{opening},{prices[i]},"
                f"{prices[i+1] if marked else 0},{risk[i]},{110+i},{rates},"
                f"{2200001 if marked else 0},{2 if marked else 1},half_even,{day+i}")

    with subprocess.Popen([binary, path, market, str(day)], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as proc:
        def send(op, i=0, expect="applied", terms=None):
            if terms is None:
                terms = snapshot(i, True) + " " + snapshot(i+1)
            print(f"{op} {market} {day+i} {day+i+1} {i+3} {terms}", file=proc.stdin, flush=True)
            assert select.select([proc.stdout], [], [], 12)[0], "owner blocked"
            parts = proc.stdout.readline().split()
            assert len(parts) >= 9 and parts[8] == expect, parts
            if expect not in ("applied", "ready"):
                assert parts[0] == "error", parts
                return
            assert parts[0] == "ok" and len(parts) == 10, parts
            fields = dict(pair.split("=") for pair in parts[9].split("|"))
            data = {k: int(v) for k, v in fields.items()}
            assert data["version"] == 121+i and data["next_version"] == 122+i, data
            assert data["available"] >= 0
            if op in ("cutoff", "roll"):
                assert data["active_version"] == 122+i and len(data) == 4
                assert int(parts[5]) == day+i+(op == "roll")
            return int(parts[6]), data

        try:
            pair = snapshot(0, True) + " " + snapshot(1)
            for invalid in ("", snapshot(0, True), pair+" extra",
                            pair.replace("CNY", "cny"), pair.replace("001337", "000000"),
                            pair.replace("122,", "121,"), pair.replace("half_even", "up"),
                            pair.replace("300,", "0300,"), pair.replace(",110,", ",-,"),
                            pair.replace(",2,1,300,", ",2,8,300,"),
                            pair.replace(",2,1,300,", ",2,1,99999999999999999,"),
                            pair.replace(",110,", f",{2**63-1},"),
                            pair.replace(",17033,", ",17034,", 1)):
                send("cutoff", expect="invalid", terms=invalid)
            assert not (path / "primary-1").exists()
            at_cut, state = send("cutoff")
            send("roll", expect="wrong_plan", terms=pair.replace(",110,", ",112,"))
            send("settle", expect="wrong_prefix", terms=pair.replace(",110,", ",112,"))
            send("roll")
            if opening >= risk[0]:
                assert at_cut >= 2
                # More fills on the successor while yesterday remains unsettled.
                for _ in range(50):
                    time.sleep(0.05)
                    fills, _ = send("status", expect="ready")
                    if fills >= at_cut+8:
                        break
                assert fills >= at_cut+8
            else:
                assert at_cut == 0 and state["available"] == opening
            altered = snapshot(1, True).replace(",111,", ",109,") + " " + snapshot(2)
            send("cutoff", 1, "wrong_terms", altered)
            send("cutoff", 1)
            send("roll", 1)
            send("settle", 1, "wrong_prefix")
            previous, inventory, prior_ticks, total = opening, 0, 0, 0
            for i in range(3):
                if i == 2:
                    send("cutoff", i)
                _, row = send("settle", i)
                assert row["active_version"] == 123+(i == 2)
                assert row["opening"] == previous and row["prior_lots"] == inventory
                assert row["prior_ticks"] == prior_ticks and row["mark_ticks"] == prices[i+1]
                assert row["segments"] == (2 if i else 1)
                assert row["cutoff"] == day*100+2*i
                opened, ct, cy = row["opened"], row["close_today"], row["close_yesterday"]
                assert opened+ct+cy == row["lots"] and cy <= inventory and ct <= opened
                if i == 1 and opening >= risk[0] and closes:
                    assert cy and ct, row
                if not closes:
                    assert ct == cy == 0
                if opening < risk[0]:
                    assert row["lots"] == 0
                total += row["lots"]
                inventory += opened-ct-cy
                fees = (110+i)*opened + ct*700 + cy*240
                pnl = inventory*(prices[i+1]-prices[i])*6000
                margin = round(inventory*2200001/2)
                previous += pnl-fees
                assert row["position"] == inventory and row["closed_pnl"] == 0
                assert row["fee_cents"] == fees and row["mtm_pnl"] == pnl
                assert row["margin_cents"] == margin and row["balance"] == previous
                assert row["settled_available"] == previous-margin
                prior_ticks = prices[i+1]
                count, published = send("publish", i)
                assert count >= total
                if opening >= risk[0]:
                    assert count > total
                for key in row:
                    if key != "available":
                        assert row[key] == published[key]
                send("publish", i, "wrong_prefix")
            send("roll", 2)
        finally:
            proc.stdin.close()
            assert proc.wait(timeout=12) == 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        daily(sys.argv[1], root / "daily")
        daily(sys.argv[1], root / "insufficient", opening=1000)
        daily(sys.argv[1], root / "open-only", closes=False)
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
