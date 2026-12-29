"""Forward a live offline actor's heartbeat probes across a private UDP link.

The default mode requires a disposable Linux guest with Python 3.12, ip, tc
and netem. It creates a new network namespace before touching the loopback
device. Portable CTest uses --loopback to discard the fourth probe in the
relay instead. Commands, reports and the shutdown channel remain on stdio.
"""
import argparse
import os
import re
import socket
import subprocess
import sys


def check(ok, detail):
    if not ok:
        raise RuntimeError(detail)


def probe(sender, link, token, loopback):
    packet = f"PING {token}\n".encode("ascii")
    if not loopback:
        if token == 4:
            subprocess.run(["tc", "qdisc", "add", "dev", "lo", "root", "netem",
                            "loss", "100%"], check=True)
        elif token == 5:
            subprocess.run(["tc", "qdisc", "del", "dev", "lo", "root"], check=True)
    check(sender.send(packet) == len(packet), "short UDP probe")
    if token == 4 and not loopback:
        # A socket timeout alone is insufficient evidence of an injected loss.
        try:
            link.recv(512)
        except socket.timeout:
            stats = subprocess.check_output(["tc", "-s", "qdisc", "show", "dev", "lo"],
                                            text=True)
            check(re.search(r"\bdropped 1\b", stats), stats)
            print("DROPPED 4 netem", flush=True)
            return None
        raise RuntimeError("netem failed to drop heartbeat")
    received = link.recv(512)
    check(received == packet, received)
    if token == 4:
        print("DROPPED 4 loopback_relay", flush=True)
        return None
    return received


def main(actor, loopback):
    if not loopback:
        os.unshare(os.CLONE_NEWNET)
        subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as link, \
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        link.bind(("127.0.0.1", 0))
        sender.connect(link.getsockname())
        link.connect(sender.getsockname())
        link.settimeout(0.08)
        token = 0
        # The actor replies on its inherited stdout. Only the diagnostic
        # DROPPED marker comes from this relay, never PONG or a trading fact.
        with subprocess.Popen([actor, "live"], stdin=subprocess.PIPE) as child:
            try:
                for line in sys.stdin.buffer:
                    if line.startswith(b"PING "):
                        token += 1
                        check(token <= 5 and line == f"PING {token}\n".encode("ascii"), line)
                        line = probe(sender, link, token, loopback)
                        if line is None:
                            continue
                    child.stdin.write(line)
                    child.stdin.flush()
                    if line == b"STOP\n":
                        check(token == 5 and child.wait(timeout=5) == 0, "incomplete partition")
                        return
                raise RuntimeError("missing STOP")
            finally:
                if child.poll() is None:
                    child.kill()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--loopback", action="store_true", help="drop in the relay without netem")
    parser.add_argument("actor")
    args = parser.parse_args()
    main(args.actor, args.loopback)
