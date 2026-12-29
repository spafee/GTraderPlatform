"""Independent sessions can keep trading while another account is frozen."""
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def read_line(proc, expected):
    line = proc.stdout.readline().strip()
    print(line, flush=True)
    tag, *items = line.split()
    assert tag == expected
    return dict((key, int(value)) for key, value in (item.split("=") for item in items))


def send(proc, request):
    proc.stdin.write(request + "\n")
    proc.stdin.flush()


def scenario(base, name, command, frozen, *, corrupt=None, retry=True, accounts=4, large=False):
    root, config = base / name, base / (name + ".cfg")
    settings = dict(accounts=accounts, strategies=2, contracts=2, rounds=6, depth=2,
                    segments=1, slots=3, interval_us=0, day=20241128, mixed=1,
                    order_slots=8 * accounts + 1, budget_mib=1024)
    if large:
        settings.update(strategies=1, contracts=1, rounds=3, depth=1, mixed=0,
                        order_slots=500000, budget_mib=4096)
    routes = settings["strategies"] * settings["contracts"]
    per_group = settings["rounds"] * routes
    cutoff = max(settings["depth"], (settings["rounds"] + 1) // 2)
    continued = per_group - cutoff * routes
    working = settings["depth"] * routes
    held_lots = working + (working // 2 if settings["mixed"] else 0)
    config.write_text("".join(f"{key}={value}\n" for key, value in settings.items()))
    args = [sys.argv[1], "--daily-groups", str(root), str(config)]

    def check_files(held, resumed=()):
        for i in range(accounts):
            directory = root / str(10 + i)
            for path in ["new-requery" if i in resumed else "new", "continuation"]:
                file = directory / path
                if i in held:
                    assert not file.exists()
                else:
                    assert file.stat().st_size > 0

    with subprocess.Popen(args, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as p:
        ready = read_line(p, "daily_groups_ready")
        assert ready["groups"] == accounts and ready["orders"] == accounts * cutoff * routes
        assert ready["working"] == accounts * working and ready["slots"] == settings["order_slots"]
        assert len({(root / str(10 + i) / "manifest").read_text().splitlines()[0]
                    for i in range(accounts)}) == accounts
        if corrupt:
            with (root / "12" / corrupt).open("ab") as file:
                file.write(b"x")
        send(p, command)
        partial = read_line(p, "daily_groups_progress")
        assert partial["frozen"] == len(frozen) and partial["working"] == len(frozen) * working
        assert partial["new"] == (accounts - len(frozen)) * continued
        assert partial["held"] == len(frozen) * held_lots
        check_files(frozen)
        shared = command == "--resume-shared"
        if frozen and not shared:
            if retry:
                # A final rejection can leave a writer created before activation.
                # Simulate this output even when this fixture rejected earlier.
                old = root / "10" / "new"
                old.write_bytes(b"abandoned writer")
                identity = old.stat().st_ino
                send(p, "--requery-groups")
            else:
                p.stdin.close()
        final = read_line(p, "daily_groups_complete")
        remaining = ({2} if corrupt else set()) if retry and not shared else frozen
        assert final["frozen"] == len(remaining)
        assert final["new"] == (accounts - len(remaining)) * continued
        assert final["orders"] == accounts * per_group - len(remaining) * continued
        assert final["held"] == len(remaining) * held_lots
        assert p.wait(timeout=60) == (2 if remaining else 0)
        check_files(remaining, frozen - remaining)
        if frozen and retry and not shared:
            assert old.stat().st_ino == identity and old.read_bytes() == b"abandoned writer"


def lose_evidence(base, during_trade):
    # Both groups have grants when the first owner starts appending fresh reports.
    # Damage either the running group or the group waiting to use its authority.
    root = base / ("running" if during_trade else "waiting")
    config = root.with_suffix(".cfg")
    config.write_text("accounts=2\nstrategies=1\ncontracts=1\nrounds=12\ndepth=2\n"
                      "segments=1\nslots=3\ninterval_us=100000\nday=20241128\nbudget_mib=512\n")
    with subprocess.Popen([sys.argv[1], "--daily-groups", str(root), str(config)], text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
        ready = read_line(p, "daily_groups_ready")
        send(p, "--resume-groups")
        first = root / "10" / "new"
        before = (root / "10" / "origin").stat().st_size
        until = time.monotonic() + 20
        while not first.exists() or first.stat().st_size <= before:
            assert p.poll() is None and time.monotonic() < until
            time.sleep(.002)
        if during_trade:
            (root / "10" / "origin").rename(root / "detached")
            out, err = p.communicate(timeout=20)
            assert p.returncode == 1 and "daily supervisor blocked" in err, (out, err)
            assert not (root / "10" / "continuation").exists()
        else:
            # Same size and identity. A fresh checksum is needed after the wait.
            with (root / "11" / "manifest").open("r+b") as file:
                file.write(b"X")
            progress = read_line(p, "daily_groups_progress")
            assert progress["frozen"] == 1 and progress["new"] == 6
            assert progress["held"] == ready["held"] // 2 and progress["working"] == 2
            send(p, "--requery-groups")
            assert read_line(p, "daily_groups_complete") == progress
            assert p.wait(timeout=20) == 2
            assert (root / "10" / "continuation").exists()
        assert not (root / "11" / "continuation").exists()


with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    lose_evidence(base, False)
    lose_evidence(base, True)
    scenario(base, "normal", "--resume-groups", set(), accounts=1)
    scenario(base, "many", "--resume-incomplete", {0, 1}, accounts=33, large=True)
    scenario(base, "shared", "--resume-shared", set(range(4)))
    scenario(base, "isolated", "--resume-incomplete", {0, 1})
    scenario(base, "declined", "--resume-incomplete", {0, 1}, retry=False)
    for path in ("origin", "manifest", "copy"):
        scenario(base, path, "--resume-incomplete", {0, 1, 2}, corrupt=path)
