"""Check the timing contract on real ten-segment output, without latency gates."""
import subprocess
import sys


def rows(output, key):
    records = []
    for line in output.splitlines():
        if not line.startswith(key + "="):
            continue
        row = {}
        for field in line.split():
            name, value = field.split("=")
            if name in row or (int(value) < 0 and name != "stage_margin_ns"):
                raise ValueError(field)
            row[name] = int(value)
        records.append(row)
    if len(records) != 9:
        raise ValueError((key, len(records)))
    return records


def check(row, total, *parts):
    if row[total] != sum(row[p] for p in parts):
        raise ValueError((total, row))


def check_syncs(output, cuts):
    records = {}
    for line in output.splitlines():
        if not line.startswith("archive_sync="):
            continue
        stream, *fields = line.split()
        timings = {}
        for field in fields:
            name, value = field.split("=")
            if name in timings or int(value) < 0:
                raise ValueError(field)
            timings[name] = int(value)
        key = stream.split("=")[1], timings["term"]
        if (key in records or not timings["calls"] or timings["failed"] or timings["stalls"]
                or timings["peak_ns"] > timings["total_ns"] or not timings["peak_start_ns"]):
            raise ValueError(line)
        records[key] = timings
    expected = {("native", 0)}
    for term in range(1, 11):
        expected.update({("primary", term), ("local", term)})
        if term <= len(cuts):
            expected.add(("origin", term))
    if set(records) != expected:
        raise ValueError(set(records) ^ expected)
    for term, cut in enumerate(cuts, 1):
        rows = cut["rows"]
        # The live writer may commit shorter batches on an empty poll.
        # A closed prefix has no such gaps.
        if (cut["pending_rows"] > rows
                or not (rows + 63) // 64 <= records["primary", term]["calls"] <= rows
                or records["local", term]["calls"] != (rows + 511) // 512
                or records["origin", term]["calls"] != (rows + 511) // 512
                or records["local", term]["total_ns"] > cut["copy_ns"]
                or records["origin", term]["total_ns"] > cut["origin_parallel_ns"]):
            raise ValueError((term, cut))


def verify(output):
    cuts = rows(output, "settlement_generation")
    turns = rows(output, "settlement_term")
    check_syncs(output, cuts)
    for index, (cut, turn) in enumerate(zip(cuts, turns)):
        if (cut["settlement_generation"] != cuts[0]["settlement_generation"] + index
                or not cut["rows"] or turn["settlement_term"] != index + 1
                or turn["ready_at_barrier"] not in (0, 1)):
            raise ValueError((cut, turn))
        check(cut, "total_ns", "drain_ns", "copy_ns", "replay_and_origin_ns", "reconciliation_ns")
        check(cut, "replay_and_origin_ns", "launch_verify_replay_ns", "evidence_ns", "origin_wait_ns")
        check(cut, "reconciliation_ns", "compare_ns", "receipt_ns", "ledger_ns")
        if cut["origin_parallel_ns"] > cut["replay_and_origin_ns"]:
            raise ValueError(cut)
        check(turn, "turnover_ns", "queue_ns", "background_ns", "publish_wait_ns", "cleanup_ns")
        if cut["total_ns"] > turn["background_ns"]:
            raise ValueError((cut, turn))


if __name__ == "__main__":
    verify(subprocess.check_output([sys.argv[1], "--mixed"], text=True))
