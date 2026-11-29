# Offline ownership and epoch fencing simulation

## Intent and boundary

Issue #4 asks for a testable account of what happens when two nodes believe
they own one producer partition. Existing GTS1/GTW6 file identity checks and
`RetirementPublicationFenceV1` protect cooperating processes on one host;
they do not fence a remote writer or prove a replicated cut. This slice makes
the required ownership, failover and recovery rules executable before any
distributed storage or live Gateway integration is chosen.

The result is an **offline simulator**, with logical nodes and one durable
authority/receiver log on a local filesystem. It does not grant production
HA, make a local `flock` cross-host, authorize venue ACKs or orders, delete a
retired WAL, or change current Ingress/OMS/Risk/Position write paths. A caller
must never infer real ownership from this simulator's token. A future live
design requires an independently specified linearizable authority and every
external side-effect receiver to enforce the fence.

## Contract

For a fixed `(tenant, producer, partition)` scope, the authority maintains a
monotonically increasing unsigned term and one logical owner. A token binds
the exact scope, term and owner. The coordinator alone may grant or reassign
ownership; this prototype has no authentication or automatic failure
detector. Each reassignment advances the term with checked arithmetic and
persists before returning a token. Term exhaustion fails closed. The caller
may retain an old token after a partition, process pause or crash; it has no
effect once a newer term is durable.

The simulated receiver accepts a bounded `(operation ID, payload)` only when
the presented token equals its current durable owner and term. Compare and
effect are one serialized operation in the same durable log. It records the
full payload, so replay/conflict checks do not depend on a hash collision.
Within the current term, a new ID and payload returns `Applied` only after
the record and file are synced. A repeated ID with identical payload returns
`Replay` with no second effect, including when a new owner retries it after
failover. A repeated ID with different payload returns `Conflict`. A stale
token returns `Fenced` even for a repeated ID; an unavailable authority,
corrupt or incomplete committed record, unsupported version, missing durable
path or uncertain sync returns `Unavailable` and no success ACK. There is no
wall-clock lease and no claim that process time bounds availability.

The local log represents a *joint* simulated authority and receiver. The
genesis frame binds the exact scope and its own file device/inode, so a
byte-for-byte copy at a replacement pathname is still rejected on reopen.
The log is capped at 16 MiB and each effect payload at 1–1024 bytes; reaching
the cap is unavailable rather than an implicit rotation. Each
operation takes a fresh descriptor and exclusive lock, reloads and validates
the complete durable log while locked, then compares or appends before
releasing the lock. No owner holds the lock for its lifetime: a new owner can
reassign while the previous process is alive but paused, and that process
must reload authority state before its next effect. The log has
length, version, CRC and commit marker on every grant, reassignment and
effect record. It is created exclusively under a caller-supplied absolute
path, with a header CRC that checks the declared frame length before
tail truncation, no-follow open, a lock on a fresh descriptor, file and parent
directory sync, and descriptor/path identity checks. Existing-log recovery
never creates a missing path, validates every complete record, discards only
an incomplete trailing record, and reconstructs owner, term and operation
identities. A complete malformed record fails closed. Sync uncertainty may
leave a complete frame; restart may accept it, so the caller retries by ID
and never assumes that a missing ACK means no effect. A replacement path or
inherited writer descriptor is unavailable. A rename between the prewrite
identity check and the final check can leave an unacknowledged frame on the
orphaned inode; it cannot produce a successful ACK. These local mechanics
test the protocol; they are not a distributed consensus or storage guarantee.

## Linearization and crash rules

The grant/reassignment frame's durable commit precedes the new token being
returned. An effect frame's durable commit precedes `Applied`. A stale
writer racing with reassignment is decided by log order: if its effect
commits first, it is valid in the old term; if reassignment commits first,
the old token is fenced. After an uncertain write or fsync, the writer closes
itself to further operations. Calls on the same object are serialized so a
second thread cannot pass an earlier health check and commit after that
failure. An inherited object checks its construction PID before taking its
mutex and refuses child-process operations. Recovery validates the exact
surviving log;
it must not skip a corrupt complete frame or claim an ambiguous term.

The simulated receiver owns operation identity across terms. This is a
necessary condition for avoiding duplicate economic effects during failover,
but the simulator does not make `ExecutionId` scope, venue delivery, GTW6,
OMS and external order endpoints atomic with this log. Production integration
must define and test those boundaries separately. A real remote receiver
must compare the token atomically with its own side effect; checking a token
before a separate local WAL append and checking again afterward cannot
prevent a stale durable write between the checks.

## Acceptance

1. Two logical nodes receive successive terms. The previous node is fenced
   after reassignment, including after pause/resume and process restart.
   The new node can apply a new operation and replay an earlier ID without
   duplicating its effect. Conflicting payloads stay unavailable.
2. Inject crash/uncertain outcomes before and after grant, reassignment and
   effect sync. Reopen the log and verify a single monotonic term, exact
   operation identities, and replay of an unacknowledged but surviving
   effect. A torn tail is discarded; a complete corrupt frame blocks all
   grants and effects.
3. Compete two separate processes using one local log and verify the
   old-token/reassignment ordering, including reassignment while the old
   owner process remains alive. Remove or replace the named log during an
   operation and verify fail-closed behavior. Inject an authority
   failure and verify no successful write or ACK.
4. Build and run the full local Debug/Release CTest set, review the exact
   diff, then require exact-head Ubuntu/macOS Debug/Release CI and post-merge
   main CI before integration. If CI jobs do not start, keep the PR Draft.

## Builder decisions

Use a separate `gtrader_fencing_sim` CMake library and tests, with explicit
`Simulated` naming in public types and docs. Keep the API small: acquire a
fresh owner term, reassign from authority control, submit an idempotent
operation, inspect recovered state. Use C++20 and existing POSIX conventions.
Test faults via injected sync functions and child processes; do not weaken
existing CMake or CI gates. Do not wire this simulator into live Ingress or
the current retirement fence. Fault hooks run under the object mutex and
must not call the same object's methods.
