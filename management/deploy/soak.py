"""Private owner test only. No credentials, external routes or management grants."""
import json
import os
from pathlib import Path
import select
import subprocess
import sys
import time


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def exercise(binary, root, seconds):
    root.mkdir(mode=0o700)
    opening = 100_000_000_000
    day = 20261201
    start = time.monotonic()
    last = start
    fills = 0
    previous = opening
    inventory = 0
    settled = 0

    def terms(i, mark=False):
        return (f"{121+i},001337,IF2701,CNY,2,2,1,300,{opening},{17000+i},"
                f"{17001+i if mark else 0},1000000,110,700,240,"
                f"{2200001 if mark else 0},{2 if mark else 1},half_even,{day+i}")

    with subprocess.Popen([str(binary), str(root/"owner"), "CFFEX", str(day)],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          env={"LANG": "C", "TZ": "UTC"}, text=True) as proc:
        approved = {}
        def send(op, i):
            nonlocal fills, last
            suffix = " "+approved[i] if op == "publish" else ""
            print(f"{op} CFFEX {day+i} {day+i+1} {i+3} {terms(i,True)} {terms(i+1)}{suffix}",
                  file=proc.stdin, flush=True)
            require(select.select([proc.stdout], [], [], 20)[0], "missing receipt")
            parts = proc.stdout.readline().split()
            require(len(parts) == 10 and parts[:5] == ["ok", op, "CFFEX", str(day+i), str(i+3)]
                    and parts[8] == ("ready" if op == "status" else "applied"), parts)
            row = dict((k, int(v)) for k, v in (x.split("=") for x in parts[9].split("|")))
            if op == "settle":
                approved[i] = parts[9].split("|", 4)[4]
            if op == "publish":
                require(row["settled_lots"] == settled and row["tail_lots"] == int(parts[6])-settled, row)
            now = time.monotonic()
            current = int(parts[6])
            require(current >= fills and row["available"] >= 0, parts)
            if current > fills:
                last = now
            require(now-last < 720, "paced owner has not progressed")
            fills = current
            print(json.dumps(dict(elapsed=round(now-start, 3), operation=op, active=parts[5],
                                  fills=fills, generation=parts[7], evidence=row)), flush=True)
            return row

        try:
            for i in range(3):
                if i:
                    deadline = start + seconds*i/2
                    while time.monotonic() < deadline:
                        time.sleep(min(60, max(0, deadline-time.monotonic())))
                        send("status", i-1)
                baseline = fills
                send("cutoff", i)
                send("roll", i)
                time.sleep(.3)
                row = send("settle", i)
                require(row["opening"] == previous and row["prior_lots"] == inventory
                        and row["mark_ticks"] == 17001+i and row["segments"] == (2 if i else 1)
                        and row["opened"] + row["close_today"] + row["close_yesterday"] == row["lots"], row)
                previous, inventory = row["balance"], row["position"]
                settled += row["lots"]
                posted = send("publish", i)
                require(fills > baseline and fills >= settled and
                        all(posted[k] == row[k] for k in row if k not in ("available", "active_version")), posted)
            print("PASS duration_seconds", seconds, "settled", settled, "fills", fills, flush=True)
        finally:
            proc.stdin.close()
            proc.wait(timeout=20)


if __name__ == "__main__":
    os.umask(0o077)
    require(len(sys.argv) == 4 and sys.argv[3] in ("smoke", "24h"), "BINARY NEW_PATH smoke|24h")
    exercise(Path(sys.argv[1]).resolve(strict=True), Path(sys.argv[2]).absolute(),
             86400 if sys.argv[3] == "24h" else 6)
