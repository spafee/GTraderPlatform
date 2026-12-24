"""Disposable loopback cluster for receiver failover tests."""
import json
import secrets
import socket
import subprocess
import time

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
        self.token = "receiver-" + secrets.token_hex(16)
        self.procs = [None] * 3
        self.reservations = [port_reservation() for _ in range(6)]
        self.clients = [endpoint(s) for s in self.reservations[:3]]
        self.peers = [endpoint(s) for s in self.reservations[3:]]
        self.ids = None
        self.cluster = None
        self.election = None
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

    def health(self, *, retry=True):
        deadline = time.monotonic()+32
        msg = ""
        while time.monotonic() < deadline:
            if any(p.poll() is not None for p in self.procs):
                raise RuntimeError("member stopped, see logs under "+str(self.root))
            status = self.ctl(self.clients, "endpoint", "status")
            if not status.returncode:
                data = json.loads(status.stdout)
                nodes = {n["Endpoint"]: n["Status"] for n in data}
                if len(data) == len(nodes) == 3 and set(nodes) == set(self.clients):
                    ids = [nodes[url]["header"]["member_id"] for url in self.clients]
                    clusters = {n["header"]["cluster_id"] for n in nodes.values()}
                    leaders = {n.get("leader", 0) for n in nodes.values()}
                    terms = {n.get("raftTerm", n["header"].get("raft_term")) for n in nodes.values()}
                    terms.update(n["header"]["raft_term"] for n in nodes.values() if "raft_term" in n["header"])
                    if (len(set(ids)) == 3 and len(clusters) == len(leaders) == len(terms) == 1 and
                            leaders.issubset(ids) and
                            all(type(x) is int and 0 < x < 2**64 for x in [*ids, *clusters, *leaders, *terms])):
                        cid = next(iter(clusters))
                        if self.ids is not None and (ids != self.ids or cid != self.cluster):
                            raise RuntimeError("member or cluster identity changed")
                        self.cluster, self.ids = cid, ids
                        healthy = self.ctl(self.clients, "endpoint", "health")
                        if not healthy.returncode:
                            leader, term = next(iter(leaders)), next(iter(terms))
                            self.election = leader, term
                            log("healthy", cluster_id=str(cid), members=[str(x) for x in ids],
                                leader=str(leader), raft_term=str(term))
                            return
                        msg = healthy.stderr
            else:
                msg = status.stderr
            if not retry:
                break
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
