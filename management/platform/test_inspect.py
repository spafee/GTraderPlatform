"""Exercise the offline reader against an independently generated, stopped run."""
from collections import Counter
import json
import struct
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def inventory(root):
    return {p: (p.stat().st_mtime_ns, p.read_bytes()) for p in root.rglob("*") if p.is_file()}


def verify(rows, end):
    assert (end["basis"], end["segments"], end["orders"], end["fills"]) == (
        "segment_projection", "4", "320", "428")
    assert (end["confirmed"], end["frozen"], end["unsettled_lots"]) == ("4", "0", "0")
    assert {(r["term"], r["day"]) for r in rows} == {
        ("1", "20261224"), ("2", "20261224"), ("3", "20261225"), ("4", "20261225")}
    assert all(r["receipt"] == "confirmed" for r in rows)

    def index(kind, keys):
        selected = [r for r in rows if r["kind"] == kind]
        keyed = {tuple(r[k] for k in keys): r for r in selected}
        assert len(keyed) == len(selected), kind
        return keyed

    # Join by immutable execution identity, never by output or arrival order.
    order_key = ("term", "account", "order")
    trade_key = order_key + ("venue", "session", "execution")
    raw, effective = index("fill", trade_key), index("effective", trade_key)
    assert len(raw) == 428 and raw.keys() == effective.keys()
    changes = Counter()
    lots = Counter()
    positions = Counter()
    last_fill = {}
    for key, line in effective.items():
        fill = raw[key]
        assert (line["original_producer"], line["original_partition"], line["original_epoch"],
                line["original_event"], line["original"], line["original_ticks"]) == (
                    fill["producer"], fill["source_partition"], fill["epoch"],
                    fill["event"], fill["lots"], fill["ticks"])
        assert line["ticks"] == "99" and line["lots"] == fill["lots"]
        if fill["ticks"] == "100":
            assert (line["change"], line["prior"], line["change_revision"]) == ("replace", "0", "1")
            assert line["producer"] != fill["producer"] and line["change_event"] == line["correction"]
            changes[line["day"]] += 1
        else:
            assert "correction" not in line
        lots[key[:3]] += int(line["lots"])
        positions[key[:2] + (line["venue"], line["instrument"])] += int(line["lots"])
        last_fill[key[:3]] = max(last_fill.get(key[:3], 0), int(fill["source_sequence"]))
    assert changes == {"20261224": 26, "20261225": 26}
    reported = index("position", ("term", "account", "venue", "instrument"))
    assert len(reported) == 16 and positions == {k: int(v["lots"]) for k, v in reported.items()}

    funds = index("funds", order_key[:2])
    orders, costs = index("order", order_key), index("cost", order_key)
    submits, accepts = index("submit", order_key), index("accepted", order_key)
    requests, cancels = index("cancel_request", order_key), index("cancelled", order_key)
    assert len(orders) == 320 and orders.keys() == costs.keys() == submits.keys() == lots.keys()
    assert len(accepts) == 108 and len(cancels) == 56 and requests.keys() == cancels.keys()
    for key, order in orders.items():
        assert order["sent"] == "1" and order["intent"] == submits[key]["intent"]
        assert int(order["accepted"]) == (key in accepts)
        if key in cancels:
            assert order["cancelled"] == "1" and requests[key]["cancel_request"] == cancels[key]["cancel_request"]
            assert last_fill[key] > int(cancels[key]["source_sequence"])
        account, cost = funds[key[:2]], costs[key]
        assert lots[key] == int(order["external"]) == 2
        assert cost["currency_id"] == account["currency_id"]
        assert int(cost["fee"]) == lots[key] * int(account["fee_rate"])
        assert int(cost["used_margin"]) == lots[key] * int(account["margin_rate"])
        assert int(cost["notional"]) == lots[key] * 99 * 100
    assert len(funds) == 8
    for key, account in funds.items():
        assert (account["currency"], account["minor_units"], account["filled"]) == ("USD", "2", "80")
        for field in ("fee", "used_margin", "frozen_margin", "frozen_fees"):
            assert int(account[field]) == sum(int(c[field]) for k, c in costs.items() if k[:2] == key)
        assert int(account["available"]) == int(account["opening"]) - 80 * (100 + 2)


def exercise(reader, simulator, scenario, root):
    run = root / "run"
    subprocess.run([simulator, "--run", run, scenario], check=True, timeout=20)

    def inspect(*args, rejected=False):
        before = inventory(root)
        result = subprocess.run([reader, run, scenario, *args], capture_output=True, text=True, timeout=10)
        assert inventory(root) == before, "inspection modified evidence"
        rows = [json.loads(line) for line in result.stdout.splitlines()]
        if rejected:
            assert result.returncode != 0 and rows and not any(r["kind"] == "end" for r in rows)
            return result.stderr
        assert result.returncode == 0, result.stderr
        end = rows.pop()
        assert end["kind"] == "end" and all(r["kind"] != "end" for r in rows)
        return rows, end

    # Existing consumers compare full JSON objects except receipt. Even a new
    # field on one kind would invalidate the old run during receipt lookup.
    def paired():
        legacy, end = inspect()
        rows, extended_end = inspect("--extended")
        assert end == extended_end and len(legacy) == len(rows) == 2060
        for old, row in zip(legacy, rows):
            kind = row["kind"]
            extra = {
                "funds": {"currency", "currency_id", "currency_revision", "minor_units"},
                "position": set(),
                "order": {"intent", "sent", "accepted"},
                "cost": {"currency_id"},
                "effective": {"original_producer", "original_partition", "original_epoch", "original_event"},
            }.get(kind, {"producer", "source_partition", "epoch", "intent"})
            if kind == "effective" and "correction" in row:
                extra.update(("change", "change_partition", "change_event"))
            assert row.keys() - old.keys() == extra, kind
            assert old == {k: v for k, v in row.items() if k not in extra}, kind
        return rows, end

    bad = subprocess.run([reader, run, scenario, "--unknown"], capture_output=True, timeout=10)
    assert bad.returncode != 0 and not bad.stdout
    original = paired()
    verify(*original)
    # A valid independent control envelope can still contain a conflicting
    # economic observation. Only the opt-in diagnostic goes to stderr.
    def difference(*args, rejected=False):
        before = inventory(root)
        proc = subprocess.run([reader, run, scenario, *args, "--difference"],
                              capture_output=True, text=True, timeout=10)
        assert inventory(root) == before
        assert (proc.returncode != 0) == rejected, proc.stderr
        out = [json.loads(line) for line in proc.stdout.splitlines()]
        assert out and (out[-1]["kind"] != "end") == rejected
        lines = [json.loads(line) for line in proc.stderr.splitlines() if line.startswith("{")]
        assert len(lines) == 1, proc.stderr
        return lines[0], out

    proof = root / "run.control/4.proof"
    raw = proof.read_bytes()
    layout = struct.Struct("=" + str(len(raw) // 8) + "Q")
    words = list(layout.unpack(raw))
    assert words[21:23] == [2, 4]
    account = 25
    position = account + 14 * words[21]
    order = position + 4 * words[22]
    # Re-encode each modified business observation with the fixture's stamp.
    def change(*indices):
        values = words.copy()
        for i in indices:
            values[i] += 1
        stamp = 14695981039346656037
        for value in values[:-1]:
            stamp = ((stamp ^ value) * 1099511628211) % 2**64
        values[-1] = stamp
        proof.write_bytes(layout.pack(*values))

    for index, field, key in ((account + 8, "funds.available", account),
                              (account + 13, "risk.available_lots", account),
                              (position + 3, "position.lots", position),
                              (order + 8, "order.reserved", order)):
        change(index)
        diff, _ = difference("--extended", rejected=True)
        assert diff["kind"] == "replay_difference" and diff["field"] == field, diff
        assert diff["account"] == str(words[key]) and diff["term"] == "4"
        assert diff["generation"] == str(words[3]) and diff["day"] == str(words[5])
        assert diff["cut"] == str(words[14]) and "ordinal" not in diff
        assert diff["evidence"] == str(words[index] + 1) and diff["replay"] == str(words[index])
        if key != account:
            assert diff["venue"] == str(words[key + 1]) and diff["instrument"] == str(words[key + 2])
        if key == order:
            assert diff["order"] == str(words[key + 3])
        inspect(rejected=True)
    change(account + 8, position + 3, order + 8)
    assert difference(rejected=True)[0]["field"] == "funds.available"
    proof.write_bytes(raw)
    assert paired() == original

    # Rotating telemetry is not an authoritative execution history.
    (run / "telemetry").rename(root / "telemetry")
    assert paired() == original

    def check_frozen(state):
        rows, end = paired()
        diff, observed = difference("--extended")
        assert observed == rows + [end]
        assert diff["field"] == "settlement." + state and diff["term"] == "4"
        assert "account" not in diff and "order" not in diff
        assert (end["confirmed"], end["frozen"], end["unsettled_lots"]) == ("3", "1", "160")
        assert end["frozen_lots"] == "0"  # No live working lots in this fixture.
        assert end["unknown" if state == "unknown" else "conflicts"] == "1"
        assert all(r["receipt"] == (state if r["term"] == "4" else "confirmed") for r in rows)

    receipt = run / "warm/4/committed"
    saved = receipt.rename(root / "saved")
    check_frozen("unknown")
    saved.rename(receipt)
    assert paired() == original
    data = receipt.read_bytes()
    receipt.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
    check_frozen("conflict")
    receipt.write_bytes(data)
    # Confirmed segments alone cannot prove a complete run.
    closed = root / "run.control/closed"
    closed.rename(saved)
    _, end = paired()
    assert (end["confirmed"], end["frozen"]) == ("4", "1")
    saved.rename(closed)
    # The first three segments may have been streamed before the tail fails.
    tail = root / "run.control/4.owner"
    tail.write_bytes(tail.read_bytes()[:-1])
    inspect(rejected=True)
    inspect("--extended", rejected=True)
    # A truncated owner cannot establish a cut for economic attribution.
    assert "replay_difference" not in inspect("--difference", rejected=True)


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        exercise(*sys.argv[1:], Path(tmp))
