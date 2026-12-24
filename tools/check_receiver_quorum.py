"""Run the manual receiver/writer fence against three disposable loopback members."""
import argparse
import json
from pathlib import Path
import selectors
import subprocess
import tempfile
import time

from receiver_cluster import Cluster, stop


def phase(actor, expected):
    with selectors.DefaultSelector() as selector:
        selector.register(actor.stdout, selectors.EVENT_READ)
        if not selector.select(25) or actor.stdout.readline() != expected + b"\n":
            raise RuntimeError(f"missing phase {expected!r}, status {actor.poll()}")


def exercise(cluster, binary):
    cluster.start()
    command = [binary, str(cluster.cluster)]
    # Original competing receiver/writer process test on a healthy cluster.
    subprocess.run(command + cluster.clients, check=True, timeout=45, env=cluster.env)
    cluster.health()
    leader, term = cluster.election
    first = cluster.ids.index(leader)
    second, third = (i for i in range(3) if i != first)
    endpoints = [cluster.clients[i] for i in (first, second, third)]
    actor = cluster.probe = subprocess.Popen(
        command + endpoints + ["--leader-loss"], stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, bufsize=0, env=cluster.env)
    phase(actor, b"READY")
    cluster.health()
    if cluster.election != (leader, term):
        raise RuntimeError("leader changed before fault injection")
    start = time.monotonic()
    cluster.procs[first].kill()
    cluster.procs[first].wait(timeout=5)
    while time.monotonic() - start < 20:
        check = cluster.ctl(endpoints[1:], "endpoint", "status")
        if not check.returncode:
            nodes = [row["Status"] for row in json.loads(check.stdout)]
            leaders = {node.get("leader", 0) for node in nodes}
            if (len(nodes) == 2 and len(leaders) == 1 and
                    {n["header"]["member_id"] for n in nodes} ==
                    {cluster.ids[second], cluster.ids[third]} and
                    leaders <= {cluster.ids[second], cluster.ids[third]} and
                    all(node["header"]["cluster_id"] == cluster.cluster and
                        node["header"]["raft_term"] > term for node in nodes) and
                    not cluster.ctl(endpoints[1:], "endpoint", "health").returncode):
                break
        time.sleep(0.1)
    else:
        raise RuntimeError("no verified replacement leader")
    actor.stdin.write(b"NEXT\n")
    phase(actor, b"MAJORITY")
    print("majority_ms", round((time.monotonic() - start) * 1000), flush=True)
    stop(cluster.procs[third])
    probe = cluster.ctl(endpoints[1:2], "get", cluster.token, deadline="3s")
    if (cluster.procs[second].poll() is not None or not probe.returncode or
            not any(msg in probe.stderr for msg in ("deadline exceeded", "no leader", "timed out"))):
        raise RuntimeError("did not establish loss of quorum")
    actor.stdin.write(b"NEXT\n")
    phase(actor, b"MINORITY")
    for i in (first, third):
        cluster.launch(i, restart=True)
    cluster.health()
    actor.stdin.write(b"NEXT\n")
    phase(actor, b"RESTORED")
    if actor.wait(timeout=5):
        raise RuntimeError("receiver recovery failed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("etcd_dir", type=Path)
    parser.add_argument("binary", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        cluster = Cluster(args.etcd_dir, Path(tmp) / "quorum")
        try:
            exercise(cluster, str(args.binary.resolve(strict=True)))
        finally:
            cluster.close()


if __name__ == "__main__":
    main()
