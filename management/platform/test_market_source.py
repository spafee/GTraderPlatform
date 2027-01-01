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
        approved = {}
        def send(op, i=0, expect="applied", terms=None):
            if terms is None:
                terms = snapshot(i, True) + " " + snapshot(i+1)
            if op == "publish":
                terms += " " + (approved[i]+"0" if expect == "mismatch" else approved[i])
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
            if op == "settle":
                approved[i] = parts[9].split("|", 4)[4]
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
                send("publish", i, "mismatch")
                count, published = send("publish", i)
                assert published["base"] == previous-margin and published["carried"] == inventory
                assert published["settled_lots"] == total and published["tail_lots"] == count-total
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


def revised(binary, path):
    """Correct a draft, replay two days and charge the next day from the new mark."""
    start, market, initial = 20261201, "SHFE", 10000000

    def terms(i, version=None, mark=0, fee=3):
        return (f"{version or 201+i},8001001,AG2703,CNY,2,1,0,1,{initial},{100+i*2},"
                f"{mark},1500,{fee},4,5,{1700 if mark else 0},1,half_up,{start+i}")

    def command(op, i):
        return (f"{op} {market} {start+i} {start+i+1} {11+i} "
                f"{terms(i, mark=102+2*i)} {terms(i+1)}\n")

    def recompute(i, before, previous, mark, fee):
        row = before.copy()
        row.update(mark_ticks=mark, opening=previous["balance"], prior_ticks=previous["mark_ticks"])
        price = 100 + 2*i
        row["fee_cents"] = row["opened"]*fee + row["close_today"]*4 + row["close_yesterday"]*5
        row["closed_pnl"] = (price-row["prior_ticks"])*row["close_yesterday"]*100
        row["mtm_pnl"] = ((row["prior_lots"]-row["close_yesterday"])*(mark-row["prior_ticks"]) +
                          (row["opened"]-row["close_today"])*(mark-price))*100
        row["balance"] = row["opening"]+row["closed_pnl"]+row["mtm_pnl"]-row["fee_cents"]
        row["settled_available"] = row["balance"]-row["margin_cents"]
        return row

    def proof(row):
        return "|".join(f"{k}={v}" for k, v in row.items())

    def adjust(source, delta):
        row = source.copy()
        row["position"] += delta
        row["margin_cents"] = row["position"]*1700
        row["settled_available"] = row["balance"]-row["margin_cents"]
        row["adjustment"] = source.get("adjustment", 0)+delta
        if not row["adjustment"]:
            del row["adjustment"]
        return row

    def carry(source, delta):
        row = source.copy()
        row["prior_lots"] += delta
        row["position"] += delta
        row["margin_cents"] = row["position"]*1700
        return row

    def entry(i, old, new, row, fee=3, delta=0):
        base = f"{terms(i,new,row['mark_ticks'],fee)}@{row['cutoff']}@{old}@{proof(row)}"
        return base + (f"@{delta}" if delta else "")

    with subprocess.Popen([binary, path, market, str(start), "--multiplex"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0) as proc:
        approved = {}
        def response(op, expect="applied"):
            assert select.select([proc.stdout], [], [], 12)[0], f"owner blocked on {op}"
            out = proc.stdout.readline().decode().split()
            assert out[1] == op and out[8] == expect, out
            if expect not in ("ready", "applied"):
                assert out[0] == "error"
                return
            assert len(out) == 10 and out[0] == "ok"
            data = dict((k, int(v)) for k, v in (field.split("=") for field in out[9].split("|")))
            if op == "settle":
                approved[int(out[3])-start] = out[9].split("|", 4)[4]
            if op in ("publish", "revise"):
                assert data["settled_lots"]+data["tail_lots"] == int(out[6])
                assert data["live_position"] == data["carried"]+data["tail_position"]
                assert data["base"] == data["settled_available"] and data["carried"] == data["position"]
            return out, data

        def send(op, i, expect="applied"):
            line = command(op, i)
            if op == "publish":
                line = line.strip()+" "+approved[i]+chr(10)
            proc.stdin.write(line.encode())
            return response(op, expect)

        def correction(i, previous, chain, expect="applied", mode="published"):
            proc.stdin.write((f"revise {market} {start+i} {start+i+1} 888 {previous} {mode} "
                              f"{chain}\n").encode())
            result = response("revise", expect)
            if result:
                out, data = result
                assert data["revision"] == previous+1
                evidence = chain.split(";")[-1].split("@")[3]
                assert int(out[7]) == data["cutoff"] and out[9].endswith(evidence)
                return out, data

        def receipt(data):
            return {k: v for k, v in data.items() if k not in {
                "active_version", "version", "next_version", "available"}}

        try:
            cut, _ = send("cutoff", 0)
            # One atomic pipe write. The control loop must service the roll
            # before collecting the settlement completion, even on a fast host.
            proc.stdin.write((command("settle", 0)+command("roll", 0)).encode())
            roll, _ = response("roll")
            ack, data = response("settle")
            assert int(roll[5]) == int(ack[5]) == start+1 and int(ack[6]) > int(cut[6])
            origin = dict(balance=initial, mark_ticks=0)
            first = recompute(0, receipt(data), origin, 101, 17)
            one = entry(0, 201, 301, first, 17)
            correction(0, 0, one, "wrong_tip")
            bad = dict(first, balance=first["balance"]+1)
            correction(0, 0, entry(0, 201, 301, bad, 17), "mismatch", "prepared")
            correction(0, 0, one.replace("AG2703", "AG2704"), "invalid", "prepared")
            correction(0, 0, one.replace(",100,101,", ",102,101,"), "stale", "prepared")
            correction(0, 0, entry(0, 201, 201, first, 17), "stale", "prepared")
            # The next day's first sell has already consumed yesterday's
            # lot. A mathematically valid flat close cannot replace it.
            drop = -first["position"]
            assert drop < 0
            remove = entry(0, 201, 301, adjust(first, drop), 17, drop)
            correction(0, 0, remove, "position_conflict", "prepared")
            correction(0, 0, one, mode="prepared")
            send("publish", 0, "wrong_prefix")
            correction(0, 0, one, "stale")
            send("cutoff", 1)
            send("roll", 1)
            _, second = send("settle", 1)
            second = receipt(second)
            assert second == recompute(1, second, first, 104, 3)
            assert second["close_yesterday"] and second["closed_pnl"] > 0
            send("publish", 1)

            first = recompute(0, first, origin, 103, 6)
            second = recompute(1, second, first, 104, 3)
            assert second["closed_pnl"] < 0
            chain = entry(0, 301, 401, first, 6) + ";" + entry(1, 202, 202, second)
            correction(1, 1, chain.split(";")[0], "invalid")
            correction(1, 1, chain.replace("@301@", "@201@"), "stale")
            correction(1, 1, chain.replace(";202,", ";212,"), "stale")
            late, _ = correction(1, 1, chain)
            assert int(late[5]) == start+2 and int(late[6]) > int(ack[6])
            correction(1, 1, chain, "stale")
            # Change the latest mark without changing its tariff version.
            second = recompute(1, second, first, 105, 3)
            correction(1, 2, entry(1, 202, 202, second))
            # Wait until the active day has closed both old and new lots.
            # Increase a historical day, then decrease it while actual fills
            # continue. Preserve precisely the original closing categories.
            deadline = time.monotonic() + 8
            while True:
                stat, _ = send("status", 2, "ready")
                if int(stat[6])-second["lots"]-first["lots"] > second["position"]+4:
                    break
                assert time.monotonic() < deadline
                time.sleep(.05)
            count = int(stat[6])
            for previous, delta in ((3, 100), (4, -2)):
                first = adjust(first, delta)
                second = recompute(1, carry(second, delta), first, 105, 3)
                chain = entry(0, 401, 401, first, 6, delta) + ";" + entry(1, 202, 202, second)
                correction(1, previous, chain+"@1", "invalid")
                correction(1, previous, chain.replace(f"@{delta};", "@0;"), "invalid")
                correction(1, previous, chain.replace(f"@{delta};", "@1;"), "mismatch")
                correction(1, previous, chain)
                correction(1, previous, chain, "stale")
            time.sleep(.25)
            send("cutoff", 2)
            after, third = send("settle", 2)
            third = receipt(third)
            assert int(after[6]) > count and third["prior_lots"] == second["position"]
            assert third["close_today"] > 0 and third["close_yesterday"] < third["prior_lots"]
            assert third["position"] == third["prior_lots"]+third["opened"]-third["close_today"]-third["close_yesterday"]
            assert third["margin_cents"] == third["position"]*1700
            assert third == recompute(2, third, second, 106, 3)
            send("publish", 2)
            send("roll", 2)
        finally:
            proc.stdin.close()
            assert proc.wait(timeout=12) == 0


def family(binary):
    # Two instruments use the same account balance, even across traders.
    first = "1 2 3 4 5 6 1 7 2 3 0 5 2 1 100 1000 500 10 200 4"
    second = "2 2 8 4 9 6 1 7 2 3 1 5 0 0 101 1000 500 10 0 0"

    def run(row):
        return subprocess.run([binary, "--family-admission-v1"], text=True,
                              input=f"1 1500 2\n{first}\n{row}\n",
                              capture_output=True, timeout=5)

    result = run(second)
    assert result.returncode == 0 and result.stdout.splitlines() == [
        "1 7 2 1 3 0 1 796 1296 2 3 0 2",
        "2 7 2 1 3 1 0 796 1296 0 0 0 0",
    ], result
    for index, value in [(0, 1), (1, 10), (5, 11), (6, 2), (7, 8), (8, 4),
                         (9, 4), (10, 2), (12, 6), (15, 999), (16, 2**63-1)]:
        fields = second.split()
        fields[index] = str(value)
        failed = run(" ".join(fields))
        assert failed.returncode != 0 and not failed.stdout, failed
    assert run(second + " extra").returncode != 0

    def series(rows):
        return subprocess.run([binary, "--family-admission-v2"], text=True,
                              input=f"1 1500 {len(rows)}\n" + "\n".join(rows) + "\n",
                              capture_output=True, timeout=5)

    # One cancellation releases only after the first cut, then a second
    # trader fills on the same instrument. A third cut sees both holds.
    fill = "2 2 8 4 5 6 1 7 2 3 1 5 5 0 101 1000 500 10 500 10"
    last = second.replace("2 ", "3 ", 1)
    rows = ["1 " + first, "2 " + fill, "3 " + last]
    result = series(rows)
    assert result.returncode == 0 and result.stdout.splitlines() == [
        "1 1 7 2 1 3 0 1 796 1296 2 3 0 2",
        "2 2 7 2 1 3 0 2 286 786 5 0 0 -3",
        "3 3 7 2 1 3 1 0 286 786 0 0 0 0",
    ], result
    for bad in (["0 " + first], ["2 " + first, "1 " + fill],
                ["1 " + first, "65 " + fill], ["1 " + first, "2 " + fill.replace("1000", "2000")]):
        failed = series(bad)
        assert failed.returncode != 0 and not failed.stdout, failed


    # Opening a long and a short does not net their available close claims.
    # First close releases floor(301/3) and the last two release the residual.
    def intraday(data):
        return subprocess.run([binary, "--family-book-v2"], text=True,
                              input=data, capture_output=True, timeout=5)

    def leg(sell, lots, filled, margin, unit, close, hedge=0, route=6, version=1):
        return (f"1 1500 1\n1 1 2 3 4 5 {route} {version} 7 2 3 {sell} {lots} {filled} 0 "
                f"{unit} 1000 {margin} 0 {margin} 0 {close} {hedge} 1 {unit}\n")

    base = leg(0, 3, 3, 301, 100, 0) + leg(1, 3, 3, 300, 100, 0)
    part = leg(1, 1, 1, 0, 101, 1)
    rest = leg(1, 2, 2, 0, 99, 1)
    series_result = intraday(base + part + rest + leg(0, 3, 3, 0, 99, 1))
    assert series_result.returncode == 0, series_result
    assert series_result.stdout.splitlines()[4::2] == [
        "1 1 7 2 1 3 0 3 500 1000 1 0 0 -1 100 1",
        "1 1 7 2 1 3 0 4 699 1199 2 0 0 -3 201 -2",
        "1 1 7 2 1 3 0 5 1002 1502 3 0 0 0 300 3",
    ], series_result
    for mismatch in [{"route": 8}, {"version": 2}, {"hedge": 1}]:
        rejected = intraday(base + leg(1, 1, 1, 0, 100, 1, **mismatch))
        assert rejected.returncode == 0 and rejected.stdout.splitlines()[-2].split()[6:10] == [
            "3", "0", "399", "899"], rejected
    for bad in (leg(1, 1, 1, 10, 100, 1), leg(1, 1, 1, 0, 100, 2),
                leg(1, 3, 3, 0, 2**62, 1), leg(1, 1, 1, 0, 100, 1, hedge=2)):
        invalid = intraday(bad)
        assert invalid.returncode != 0 and not invalid.stdout, invalid

    # Limits include previously unbounded opens. Pending cancels keep
    # the full claim until the confirmed residual is known.
    def capped(data):
        return subprocess.run([binary, "--family-book-v3"], text=True,
                              input=data, capture_output=True, timeout=5)

    def opening(n, limits):
        return (f"1 1500 1\n1 1 2 8 4 9 6 1 7 2 3 1 {n} 0 0 101 1000 "
                f"{100*n} 0 0 0 0 0 1 101 {limits}\n")

    initial = opening(5, "0 0 0")
    attempt = opening(2, "2 5 6")
    pending_close = "1 -1 1 2 8 9 1 0 0 0\n"
    confirmed = "1 -1 1 2 8 9 2 2 200 0\n"
    test = capped(initial + pending_close + attempt + confirmed + attempt +
                  opening(3, "2 5 6") + opening(3, "3 10 6"))
    assert test.returncode == 0, test
    admissions = [line.split() for line in test.stdout.splitlines() if line.startswith("1 ")]
    assert [int(row[6]) for row in admissions] == [0, 5, 0, 4, 6], test
    assert [row[-2:] for row in admissions] == [
        ["0", "0"], ["5", "5"], ["2", "2"], ["4", "4"], ["4", "4"]], test
    for limits in ("-1 0 0", "0 1000000000 0", "0 0 -1", "0 1"):
        invalid = capped(opening(1, limits))
        assert invalid.returncode != 0 and not invalid.stdout, invalid

    # A pending cancellation changes the owner version, even when no new
    # admission is made. Confirmed residuals are retained by Risk only.
    cuts = subprocess.run([binary, "--family-book-v4"], text=True, capture_output=True,
                          input=initial + pending_close + attempt + confirmed + attempt, timeout=5)
    assert cuts.returncode == 0 and cuts.stdout.splitlines()[1::2] == [
        "end 1 1 1 1 1000 5 5 5",
        "end 1 1 2 1 1000 5 5 5",
        "end 1 2 3 1 1000 5 5 5",
        "end 1 2 4 1 1300 0 2 2",
        "end 1 3 5 2 1100 2 4 4",
    ], cuts

    checkpoint = subprocess.run([binary, "--family-book-v5"], text=True, capture_output=True,
                                input=initial + pending_close + confirmed + "1 -3\n1 -3\n", timeout=5)
    assert checkpoint.returncode == 0 and checkpoint.stdout.splitlines()[-6:] == 2 * [
        "balance 2 3 1000 800", "scope 2 9 0 3 2 2 -2", "end 1 1 3 1 1300 0 2 2",
    ], checkpoint
    wrong = subprocess.run([binary, "--family-book-v5"], text=True, capture_output=True,
                           input=initial + "2 -3\n", timeout=5)
    assert wrong.returncode != 0 and "scope " not in wrong.stdout

    # Register after a direct hold. A sell threshold of 101 is crossed
    # on the second observation. The original 500 must still be frozen.
    def signal(fresh, seq, bid):
        return (f"1 -4 {fresh} 1 1500 CNY 2 1 0 20261225 {seq} 101 102 103 "
                f"{bid} 102 2 3\n" + initial.split("\n", 1)[1])

    def mixed(data):
        return subprocess.run([binary, "--family-book-v6"], text=True,
                              input=data, capture_output=True, timeout=5)

    quiet = signal(1, 1, 100)
    cross = signal(0, 2, 101)
    observed = mixed(initial + quiet + cross + "1 -3\n")
    lines = observed.stdout.splitlines()
    assert observed.returncode == 0 and lines[2:4] == [
        "observed", "end 1 1 2 1 1000 5 5 5"], observed
    assert lines[-1] == "end 1 2 3 2 500 10 10 10" and lines[-3].startswith(
        "signal 2 1 CNY 2 1 0 20261225 1 ") and lines[-2].endswith(" 0 2"), observed
    for invalid in (quiet, signal(0, 3, 101), signal(0, 2, 102)):
        assert mixed(initial + quiet + invalid).returncode != 0

    # A conditional order consumes its one attempt even when risk rejects.
    def once(data):
        return subprocess.run([binary, "--family-book-v7"], text=True,
                              input=data, capture_output=True, timeout=5)

    armed = quiet.replace("1 -4 ", "1 -5 ")
    fire = cross.replace("1 -4 ", "1 -5 ")
    again = signal(0, 3, 101).replace("1 -4 ", "1 -5 ")
    # The v8 strategy cannot silently change its position purpose.
    def by_purpose(data, purpose):
        header, row = data.split("\n", 1)
        fields = row.split()
        fields[22] = str(purpose)
        return header + "\n" + " ".join(fields) + "\n"

    def book8(data):
        return subprocess.run([binary, "--family-book-v8"], text=True,
                              input=data, capture_output=True, timeout=5)

    def book9(data):
        return subprocess.run([binary, "--family-book-v9"], text=True,
                              input=data, capture_output=True, timeout=5)

    def intent(data, night):
        return data.rstrip() + f" {night}\n"

    # Locked and residual parcels keep the original holding intent. A
    # same-day close consumes FIFO and must never declare carry itself.
    def carry(sell, lots, price, closing, night):
        row = leg(sell, lots, lots, 0 if closing else 100 * lots, price, closing)
        return intent(row.rstrip() + " 0 0 0", night)

    night = carry(0, 3, 100, 0, 1)
    day = carry(0, 2, 100, 0, 0)
    unwind = carry(1, 2, 101, 1, 0)
    checked = book9(night + day + unwind + "1 -3\n")
    assert checked.returncode == 0 and "scope 2 5 0 0 3 5 3 1\n" in checked.stdout, checked
    assert "parcel " not in checked.stdout
    # A refused close advances the private attempt but consumes no public
    # serial. A later partial close must identify its lock by serial 3.
    blocked = intent(leg(1, 2, 1, 0, 101, 1).rstrip() + " 0 0 0", 0)
    proof = subprocess.run([binary, "--family-book-v10"], text=True,
                           input=unwind + night + day + blocked + "1 -3\n",
                           capture_output=True, timeout=5)
    assert proof.returncode == 0, proof
    assert [x for x in proof.stdout.splitlines() if x.startswith("parcel ")] == [
        "parcel 2 5 6 1 0 0 1 1 3 100 100 1",
        "parcel 2 5 6 1 0 0 1 1 0 100 100 1",
        "parcel 2 5 6 1 0 0 1 2 0 100 200 0",
    ], proof
    # One of three original lots survives the post-cut close. The two
    # subsequently opened lots retain their own basis across both marks.
    stamp = "4 1 2 1 20261102"
    original = "2 5 6 1 0 0 1 3 0 100 300 1"
    def publish(rev, value, margin, gain):
        return f"1 -7 {stamp} {rev} 1 {original} {value} {margin} {gain}\n"
    initial = publish(1, 110, 80, 30)
    data = (night + f"1 -6 {stamp}\n" + day + unwind + publish(1, 110, 80, 31)
            + initial + initial + publish(2, 105, 90, 15) + "1 -3\n")
    settlement = subprocess.run([binary, "--family-book-v11"], text=True,
                                input=data, capture_output=True, timeout=5)
    lines = settlement.stdout.splitlines()
    assert settlement.returncode == 0 and f"cutoff 1 {stamp} 1" in lines, settlement
    assert "parcel " + original in lines and lines.count("publish_refused") == 1
    assert lines.count(f"published 1 {stamp} 1 4") == 2
    assert lines.count(f"published 1 {stamp} 2 5") == 2
    assert "parcel 2 5 6 1 0 0 1 1 0 105 90 1" in lines
    assert "parcel 2 5 6 1 0 0 1 2 0 100 200 0" in lines
    assert lines[-1] == "end 1 3 5 3 1217 0 3 5", settlement
    assert book9(carry(1, 1, 100, 1, 1)).returncode != 0
    assert book9(carry(0, 1, 100, 0, 2)).returncode != 0
    assert book9(intent(armed, 1) + intent(fire, 0)).returncode != 0
    overnight = book9(intent(armed, 1) + intent(fire, 1) + "1 -3\n")
    assert overnight.returncode == 0 and any(
        line.startswith("working ") and line.endswith(" 1")
        for line in overnight.stdout.splitlines()), overnight

    arb = by_purpose(armed, 2)
    assert once(arb).returncode != 0
    assert book8(by_purpose(armed, 3)).returncode != 0
    assert book8(arb + fire).returncode != 0
    trade = book8(arb + by_purpose(fire, 2) + "1 -3\n")
    assert trade.returncode == 0 and trade.stdout.count("condition ") == 2, trade
    assert trade.stdout.endswith("end 1 1 2 1 1000 5 5 5\n"), trade

    accepted = once(armed + fire + "1 -3\n")
    assert accepted.returncode == 0 and accepted.stdout.count("condition ") == 2, accepted
    assert accepted.stdout.endswith("end 1 1 2 1 1000 5 5 5\n"), accepted
    assert mixed(armed).returncode != 0
    for invalid in (armed + cross, quiet + fire, armed + fire + again):
        assert once(invalid).returncode != 0

    # A quiet observation already pinned cash even though zero order
    # rows have reached risk. Update only with balanced, current bases.
    allocation = "1 -2 2\n2 3 1000 4 400\n3 1 500 2 1100\n"
    updated = cross.replace(" 7 2 3 1 5 0 0 101 1000 ", " 7 2 4 1 5 0 0 101 400 ")
    after = mixed(quiet + allocation + updated + "1 -3\n")
    assert after.returncode == 0 and after.stdout.splitlines()[:5] == [
        "observed", "end 1 0 1 0 1500 0 0 0", "fund 2 4 400 400 1500",
        "fund 3 2 1100 1100 1500", "end 1 0 2 0 1500 0 0 0"], after
    assert after.stdout.splitlines()[5].split()[6:10] == ["1", "0", "400", "1500"], after
    assert after.stdout.endswith("end 1 1 3 0 1500 0 0 0\n"), after
    refused = armed + allocation + updated.replace("1 -4 ", "1 -5 ")
    rejected = once(refused + "1 -3\n")
    assert rejected.returncode == 0 and rejected.stdout.count("condition ") == 2, rejected
    assert rejected.stdout.endswith("end 1 1 3 0 1500 0 0 0\n"), rejected
    assert once(refused + again.replace(" 7 2 3 1 5 0 0 101 1000 ", " 7 2 4 1 5 0 0 101 400 ")).returncode != 0
    for bad in (allocation, quiet + allocation.replace("3 1000", "2 1000"),
                quiet + allocation.replace("1100", "1101")):
        invalid = mixed(bad)
        assert invalid.returncode != 0 and "fund " not in invalid.stdout, invalid

    def book(data):
        return subprocess.run([binary, "--family-book-v1"], text=True,
                              input=data, capture_output=True, timeout=5)

    one = "1 1500 1\n1 " + first + "\n"
    two = "1 1500 1\n1 " + fill + "\n"
    three = "1 1500 1\n1 " + last + "\n"
    result = book(one + two + three)
    assert result.returncode == 0 and result.stdout.splitlines() == [
        "1 1 7 2 1 3 0 1 796 1296 2 3 0 2", "end 1 1",
        "1 2 7 2 1 3 0 2 286 786 5 0 0 -3", "end 1 2",
        "1 3 7 2 1 3 1 0 286 786 0 0 0 0", "end 1 3",
    ], result
    working = "1 1500 1\n1 " + second + "\n"
    pending = "1 -1 1 2 8 9 1 0 0 0\n"
    report = "1 -1 1 2 8 9 2 2 200 4\n"
    cancelled = book(working + pending + one + report + one)
    assert cancelled.returncode == 0 and cancelled.stdout.splitlines() == [
        "1 2 7 2 1 3 0 1 490 990 0 0 5 0", "end 1 1",
        "cancel 1 1 2 8 9 6 1 0 0 5 0 490 990", "end 1 1",
        "1 1 7 2 1 3 1 0 490 990 0 0 0 0", "end 1 2",
        "cancel 1 2 2 8 9 6 1 2 3 0 -2 796 1296", "end 1 2",
        "1 1 7 2 1 3 0 2 592 1092 2 3 0 2", "end 1 3",
    ], cancelled
    for invalid in [report, pending.replace("2 8", "2 3"), pending+report+report,
                    pending+report.replace("200 4","600 4"), pending+report.replace("2 2 200","2 5 200")]:
        failure = book(working + invalid)
        assert failure.returncode != 0, failure
        assert failure.stdout.count("cancel 1 2") == int(invalid == pending+report+report)
    # Cumulative partial reports, including a late trade while pending.
    partial = working.replace("5 0 0 101", "5 1 0 101").replace("500 10 0 0", "500 10 100 2")
    progress = "1 -1 1 2 8 9 3 2 200 4\n"
    request = "1 -1 1 2 8 9 1 2 200 4\n"
    late = "1 -1 1 2 8 9 3 3 300 6\n"
    confirm = "1 -1 1 2 8 9 2 4 400 8\n"
    result = book(partial + progress + request + late + confirm)
    assert result.returncode == 0 and result.stdout.splitlines()[::2] == [
        "1 2 7 2 1 3 0 1 490 990 1 0 4 -1",
        "cancel 1 3 2 8 9 6 1 2 0 3 -2 490 990",
        "cancel 1 1 2 8 9 6 1 2 0 3 -2 490 990",
        "cancel 1 3 2 8 9 6 1 3 0 2 -3 490 990",
        "cancel 1 2 2 8 9 6 1 4 1 0 -4 592 1092",
    ], result
    final = "1 -1 1 2 8 9 3 5 500 10\n"
    for prefix in (partial,partial+progress+request):
        done = book(prefix+final)
        assert done.returncode == 0 and done.stdout.splitlines()[-2] == "cancel 1 3 2 8 9 6 1 5 0 0 -5 490 990", done
    for bad in [progress,progress.replace("2 200","1 100"),final.replace("500 10","400 8"),
                progress.replace("2 200","3 100"),request.replace("200 4","300 4")]:
        assert book(partial + progress + bad).returncode != 0
    same = book(partial+progress+request+report)
    assert same.returncode == 0 and same.stdout.splitlines()[-2] == "cancel 1 2 2 8 9 6 1 2 3 0 -2 796 1296", same
    # Exhaust the shared intermediate budget. Final reports must still fit.
    large = working.replace("5 0 0 101", "300 0 0 101")
    steps = "".join(f"1 -1 1 2 8 9 3 {n} {n} 0\n" for n in range(1,257))
    terminal = book(large+steps+"1 -1 1 2 8 9 3 300 500 10\n")
    assert terminal.returncode == 0 and terminal.stdout.splitlines()[-2] == "cancel 1 3 2 8 9 6 1 300 0 0 -300 490 990", terminal
    assert book(large+steps+"1 -1 1 2 8 9 3 257 257 0\n").returncode != 0
    allocation = "1 -2 2\n1 1 500 3 100\n2 3 1000 4 1400\n"
    funded = working.replace("7 2 3 1", "7 2 4 1").replace("1000", "1400")
    moved = book(working + allocation + funded)
    assert moved.returncode == 0 and moved.stdout.splitlines()[2:] == [
        "fund 1 3 100 100 990", "fund 2 4 1400 890 990", "end 1 1",
        "1 2 7 2 1 4 0 2 380 480 0 0 5 0", "end 1 2",
    ], moved
    for invalid in [allocation.replace("1400", "1401"), allocation.replace("2 3", "2 1"),
                    allocation.replace("2 3", "1 3"), allocation.replace("4 1400", "3 1400"),
                    "1 -2 2\n1 1 500 2 1100\n2 3 1000 5 400\n"]:
        failed = book(working + invalid)
        assert failed.returncode != 0 and "fund " not in failed.stdout, failed
    for bad in [two.replace("1500", "2000"), two.replace("1000", "999"),
                "2" + two[1:], two[:-10], "1 1500 0\n"]:
        failed = book(one + bad)
        assert failed.returncode != 0 and len(failed.stdout.splitlines()) == 2, failed


if __name__ == "__main__":
    family(sys.argv[1])
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        revised(sys.argv[1], root / "revised")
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
