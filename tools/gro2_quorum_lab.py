#!/usr/bin/env python3
"""Run offline GRO2 tests against a disposable local three-node etcd cluster.

Only data under a new output directory belongs to this lab. Keep all files
for review. Supply local etcd and etcdctl binaries. Uses loopback only.
"""
import argparse
import json
import os
from pathlib import Path
import secrets
import selectors
import signal
import socket
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
HOST = "127.0.0.1"


def log(event, **fields):
    print(json.dumps(dict(event=event, **fields)), flush=True)


def stop(proc):
    if proc is not None and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(8)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(5)


def port_reservation():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind((HOST, 0))
    return s


def endpoint(reservation):
    return f"http://{HOST}:{reservation.getsockname()[1]}"


class Cluster:
    def __init__(self, binaries, output):
        self.bin = binaries.resolve(strict=True)
        self.root = output.resolve()
        self.root.mkdir(mode=0o700, parents=True, exist_ok=False)
        self.env = {"PATH": "/usr/bin:/bin", "HOME": str(self.root),
                    "TMPDIR": str(self.root), "NO_PROXY": HOST, "no_proxy": HOST}
        self.token = "gro2-" + secrets.token_hex(16)
        self.procs = [None] * 3
        self.reservations = [port_reservation() for _ in range(6)]
        self.clients = [endpoint(s) for s in self.reservations[:3]]
        self.peers = [endpoint(s) for s in self.reservations[3:]]
        self.ids = None
        self.cluster = None
        self.probe = None
        log("cluster_start", path=str(self.root), clients=self.clients, peers=self.peers)

    def launch(self, i, restart=False):
        if not restart:
            self.reservations[i].close()
            self.reservations[3+i].close()
        else:
            if (self.procs[i].poll() is None or
                    not (self.root / f"member{i}" / "member" / "wal").is_dir()):
                raise RuntimeError("refusing to restart a live or missing member")
        peers = ",".join(f"n{j}={self.peers[j]}" for j in range(3))
        cmd = [self.bin / "etcd", "--name", f"n{i}", "--data-dir", self.root / f"member{i}",
               "--listen-client-urls", self.clients[i], "--advertise-client-urls", self.clients[i],
               "--listen-peer-urls", self.peers[i], "--initial-advertise-peer-urls", self.peers[i],
               "--initial-cluster", peers, "--initial-cluster-token", self.token,
               "--initial-cluster-state", "existing" if restart else "new", "--log-level", "warn"]
        with (self.root / f"member{i}.log").open("ab") as out:
            self.procs[i] = subprocess.Popen(cmd, cwd=self.root, env=self.env, stdin=subprocess.DEVNULL,
                                             stdout=out, stderr=out, start_new_session=True)

    def ctl(self, urls, *args, deadline="2s"):
        return subprocess.run([self.bin / "etcdctl", "--endpoints="+",".join(urls),
                               "--dial-timeout=1s", "--command-timeout="+deadline,
                               "--write-out=json", *args], cwd=self.root, env=self.env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                              timeout=8, stdin=subprocess.DEVNULL)

    def health(self):
        deadline = time.monotonic()+32
        msg = ""
        while time.monotonic() < deadline:
            if any(p.poll() is not None for p in self.procs):
                raise RuntimeError("member stopped, see logs under "+str(self.root))
            status = self.ctl(self.clients, "endpoint", "status")
            if not status.returncode:
                data = json.loads(status.stdout)
                nodes = {n["Endpoint"]: n["Status"] for n in data}
                if len(nodes) == 3 and set(nodes) == set(self.clients):
                    ids = [nodes[url]["header"]["member_id"] for url in self.clients]
                    clusters = {n["header"]["cluster_id"] for n in nodes.values()}
                    leaders = {n.get("leader", 0) for n in nodes.values()}
                    if len(set(ids)) == 3 and len(clusters) == 1 and len(leaders) == 1 and next(iter(leaders)) in ids:
                        cid = next(iter(clusters))
                        if self.ids is not None and (ids != self.ids or cid != self.cluster):
                            raise RuntimeError("member or cluster identity changed")
                        self.cluster, self.ids = cid, ids
                        healthy = self.ctl(self.clients, "endpoint", "health")
                        if not healthy.returncode:
                            log("healthy", cluster_id=str(cid), members=[str(x) for x in ids],
                                leader=str(next(iter(leaders))))
                            return
                        msg = healthy.stderr
            else:
                msg = status.stderr
            time.sleep(0.15)
        raise RuntimeError("cluster unavailable "+msg[-600:])

    def start(self):
        for i in range(3):
            self.launch(i)
        self.health()

    def loss(self):
        for i in (1, 2):
            stop(self.procs[i])
        if self.procs[0].poll() is not None:
            raise RuntimeError("surviving member exited")
        # A successful TCP connection alone cannot establish loss of quorum.
        # Confirm that a linearizable read can no longer complete.
        check = self.ctl(self.clients[:1], "get", self.token, deadline="3s")
        if not check.returncode or self.procs[0].poll() is not None:
            raise RuntimeError("no proof of quorum loss")
        if "deadline exceeded" not in check.stderr and "no leader" not in check.stderr and "timed out" not in check.stderr:
            raise RuntimeError("unexpected failure during quorum probe "+check.stderr[-600:])
        log("quorum_lost", survivor=self.clients[0], stopped=self.clients[1:])

    def restore(self):
        for i in (1, 2):
            self.launch(i, restart=True)
        self.health()

    def close(self):
        stop(self.probe)
        for p in self.procs:
            stop(p)
        for s in self.reservations:
            s.close()
        log("stopped", path=str(self.root), return_codes=[p.returncode if p else None for p in self.procs])

    def check_outage(self, build):
        cmd = [str(build/"gtrader_manual_gro2_quorum_store_v1"),
               self.clients[0], str(self.cluster)]
        self.probe = subprocess.Popen(cmd, cwd=self.root, env=self.env, stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      bufsize=0, start_new_session=True)
        deadline = time.monotonic()+120
        phase = 0
        pending = b""
        with selectors.DefaultSelector() as sel, (self.root/"probe.log").open("wb") as log_file:
            sel.register(self.probe.stdout, selectors.EVENT_READ)
            while True:
                left = deadline-time.monotonic()
                if left<=0 or not sel.select(left):
                    raise TimeoutError("probe timed out")
                data = os.read(self.probe.stdout.fileno(), 4096)
                if not data:
                    break
                log_file.write(data)
                log_file.flush()
                pending += data
                if len(pending)>1024*1024:
                    raise RuntimeError("overlong probe line")
                while b"\n" in pending:
                    raw,pending = pending.split(b"\n",1)
                    line = raw.decode("utf-8", "replace").strip()
                    log("probe", line=line)
                    if line in ("READY", "OUTAGE", "RESTORED"):
                        if phase>=3 or line!=("READY", "OUTAGE", "RESTORED")[phase]:
                            raise RuntimeError("unexpected probe state "+line)
                        if phase==0:
                            self.loss()
                        if phase==1:
                            self.restore()
                        if phase<2:
                            self.probe.stdin.write(b"\n")
                            self.probe.stdin.flush()
                        phase += 1
        rc=self.probe.wait(max(0, deadline-time.monotonic()))
        if rc or phase!=3:
            raise RuntimeError(f"probe failure exit={rc} phase={phase}")
        self.health()
        log("probe_passed", phases=phase, exit_code=rc)

    def run(self, args):
        build = args.build.resolve(strict=True)
        port = self.clients[0].rsplit(":", 1)[1]
        if args.soak:
            command = [sys.executable, "-B", str(ROOT/"tools/gro2_persistent_soak.py"),
                       "--binary", str(build/"gtrader_grc2_route_outbox_v1_test"),
                       "--build-type", args.build_type,
                       "--history-format", "packed-varied-tiered" if args.tiered else "packed-varied-quorum",
                       "--history-pairs", str(args.history_pairs),
                       "--active-segment-frames", "4096", "--rate", str(args.rate),
                       "--durations", *map(str,args.durations),
                       "--quorum-port", port, "--quorum-cluster-id", str(self.cluster),
                       "--require-on-time", "--require-rolling-pps", "20",
                       "--output-dir", str(self.root/"soak")]
            # Keep the same working tree for source and dirty-diff metadata.
            result = subprocess.run(command, cwd=ROOT, env=self.env, check=False)
            self.health()
            return result.returncode
        self.check_outage(build)
        for binary, scenario in [
                ("gtrader_gro2_process_store_v1_test", "--quorum-faults"),
                ("gtrader_grc2_route_outbox_v1_test", "owner-loop-quorum-fault-before-gateway"),
                ("gtrader_grc2_route_outbox_v1_test", "owner-loop-tiered-fault-before-gateway")]:
            subprocess.run([str(build/binary), scenario, port, str(self.cluster)],
                           cwd=self.root, env=self.env, check=True, timeout=120)
            self.health()
            log("probe_passed", scenario=scenario)
        return 0


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--etcd-dir", type=Path, required=True, help="directory with etcd and etcdctl")
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True, help="new private directory")
    parser.add_argument("--soak", action="store_true", help="run two gated trials instead of fault tests")
    parser.add_argument("--tiered", action="store_true",
                        help="opt into a fresh G2W5 namespace with periodic archive audits during --soak")
    parser.add_argument("--history-pairs", type=int, default=41527)
    parser.add_argument("--rate", type=int, default=20)
    parser.add_argument("--durations", nargs=2, type=int, default=[30, 300])
    parser.add_argument("--build-type", default="Release")
    args = parser.parse_args(argv)
    if args.tiered and not args.soak:
        parser.error("--tiered requires --soak")
    return args


def main():
    args = parse_args()
    os.umask(0o077)

    def interrupted(*_):
        raise KeyboardInterrupt()

    signal.signal(signal.SIGTERM, interrupted)
    cluster = Cluster(args.etcd_dir, args.output_dir)
    try:
        cluster.start()
        return cluster.run(args)
    finally:
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        cluster.close()


if __name__ == "__main__":
    raise SystemExit(main())
