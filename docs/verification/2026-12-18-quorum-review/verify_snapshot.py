"""Read-only consistency check for the interrupted, single-writer G2W5 lab run.

This verifies a specific snapshot, not an arbitrary WAL or permission to reopen.
Raw etcd exports contain private writer state. Never print their values.
"""
import base64
import json
from hashlib import sha256
from pathlib import Path
import re
import sys
import zlib


# Pinned from the original lab log, failed worker, and two slow apply logs.
CLUSTER = 5139975888569070690
CREATED = 2405
LAST_PAIR = 3872
LAST_PLAN = LAST_PAIR + 86
FRAME = 404
SEGMENT = 4096
HISTORY = 41527
PREFIX = b"/gtrader/offline/gro2/v1/"


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def decode(value):
    return base64.b64decode(value, validate=True)


def word(value, pos):
    return int.from_bytes(value[pos:pos+8], "big")


def digest(value):
    return sha256(value).digest()


def frame_bytes(record, magic, size):
    require(len(record) == size and record[:4] == magic and
            record[4:8] == size.to_bytes(4, "big") and record[-4:] == b"COMT" and
            zlib.crc32(record[:-8]) == int.from_bytes(record[-8:-4], "big"), "frame or CRC")


def local_states(client):
    """Generate the expected sequence of (change, new witness) from local bytes."""
    packed = client / "packed"
    witness = (client / "independent.g2h").read_bytes()
    manifest = (packed / "soak-routes.g2m").read_bytes()
    root = witness[8:40]
    require(len(witness) == 232 and root != bytes(32) and len(manifest) == 784, "manifest size")
    prior, seal = bytes(32), bytes(144)
    count = 0
    for gen, frames in enumerate((SEGMENT, 2 * LAST_PAIR + 1 - SEGMENT)):
        entry = manifest[392*gen:392*(gen+1)]
        segment = packed / ("routes.gro2.g2s.1" if gen else "routes.gro2.g2s")
        raw = segment.read_bytes()
        cuts = (packed / f"soak-routes.g2m.{gen:016x}.g2c").read_bytes()
        require(len(raw) == frames * FRAME and len(cuts) == (1 + frames) * 120, "segment size")
        require(entry[:8] == b"G2M1\0\0\0\0" and entry[8:40] == root and
                word(entry, 40) == gen and entry[48:80] == prior and entry[96:216] == cuts[:120]
                and entry[216:360] == seal and digest(entry[:360]) == entry[360:], "manifest chain")
        prior = entry[360:]
        active = sha256()
        for n in range(frames + 1):
            change = b"\x02" if gen else b""
            if n:
                frame = raw[(n-1)*FRAME:n*FRAME]
                frame_bytes(frame, b"GRO2", FRAME)
                require(frame[8:12] == bytes([0, 3, 0, 1 + count % 2]) and
                        word(frame, 12) == 86 + count // 2, "plan or phase")
                if count % 2:
                    require(frame[20:396] == bytes(376), "Unknown payload")
                else:
                    require(word(frame, 44) == 902 + count // 2, "Ready order")
                active.update(frame)
                change = b"\x01" + frame
                count += 1
            cut = cuts[n*120:(n+1)*120]
            require(cut[:8] == b"G2C1\0\0\0\0" and cut[:48] == cuts[:48] and
                    word(cut, 24) == (HISTORY*2 + gen*SEGMENT)*FRAME and word(cut, 48) == n*FRAME and
                    cut[56:88] == (active.digest() if n else bytes(32)) and
                    digest(cut[:88]) == cut[88:], "cut or active prefix")
            body = b"G2H1\0\0\0\0" + entry[8:48] + prior + cut
            image = body + digest(body)
            yield change, image
        if not gen:
            seal = (packed / "routes.gro2.g2s.g2r").read_bytes()
            require(len(seal) == 144 and seal[:128] == b"G2R1\0\0\0\0" + cuts[-120:], "seal")
    require(image == witness, "local witness")


def verify(client, export, history):
    header = export["header"]
    require(header["cluster_id"] == CLUSTER and header["revision"] == 17898 and
            not export.get("more") and len(export["kvs"]) == export["count"] == 8948, "snapshot")
    keys = {decode(item["key"]): item for item in export["kvs"]}
    require(len(keys) == export["count"], "duplicate key")
    candidates = [key for key, row in keys.items() if row["create_revision"] == CREATED and
                  re.fullmatch(PREFIX + b"[a-f0-9]{64}", key)]
    require(len(candidates) == 1, "wrong namespace")
    key, = candidates
    head = keys[key]
    idle = decode(head["value"])
    token = idle[236:268]
    require(len(idle) == 268 and token != bytes(32), "pending or invalid head")
    children = {k for k in keys if k.startswith(key + b"/")}
    states = local_states(client)
    _, old = next(states)
    revision = CREATED + 1  # Single writer grant. This lab had no concurrent namespaces.
    for index, (change, new) in enumerate(states, start=1):
        version = 2*index + 1
        revision += 2
        op = key + b"/op/" + str(version).encode()
        require(op in children, "missing operation")
        children.remove(op)
        row = keys[op]
        intent = b"G2Q1" + old + token + change
        require(row["version"] == 1 and row["create_revision"] == row["mod_revision"] == revision
                and decode(row["value"]) == intent + new, f"operation {version}")
        old = new
    require(not children, "extra operation, veto or unknown key")
    require(head["version"] == version + 1 and head["mod_revision"] == revision and
            idle == b"G2Q1" + new + token, "head receipt mismatch")
    pending = history[str(revision - 1)]
    require(history[str(revision)] == head and pending["key"] == head["key"] and
            pending["create_revision"] == CREATED and pending["mod_revision"] == revision - 1 and
            pending["version"] == version and decode(pending["value"]) == intent, "historical head")
    risk, ingress = [(client / name).read_bytes() for name in ("new.grc2", "fills.gtw")]
    require(len(risk) == 380*(LAST_PAIR+1) and len(ingress) == 160*(LAST_PAIR+1), "journal size")
    risk, ingress = risk[-380:], ingress[-160:]
    frame_bytes(risk, b"GRC2", 380)
    frame_bytes(ingress, b"GTW1", 160)
    require(risk[8:12] == b"\x00\x01\x00\x01" and
            [word(risk, 12+i*8) for i in (3, 15, 28, 29, 40)] == [3873, 3873, 3873, 3883, 4774],
            "risk tail")
    require(ingress[8:10] == b"\x00\x02" and
            [word(ingress, i) for i in (19, 51, 59, 79, 87)] == [4573, 3873, 3957, 4473, 4773],
            "ingress tail")
    return dict(completed_pairs=LAST_PAIR, last_ready=LAST_PLAN, last_unknown=LAST_PLAN - 1,
                last_fill=word(ingress, 59), commit_revision=revision, intent_version=version,
                operations=index, logical_end=word(new, 104) + word(new, 128))


if __name__ == "__main__":
    root = Path(sys.argv[1])
    print(json.dumps(verify(root / "client", json.loads((root / "export.json").read_bytes()),
                            json.loads((root / "history.json").read_bytes())), sort_keys=True))
