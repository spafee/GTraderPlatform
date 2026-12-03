# Quorum-backed simulated effect authority design

Status: design candidate. Related to Issue #4 and the cross-host HA/Fencing
Runtime goal. No real venue or production authority is implied.

## Problem

GFE1 v2 durably checks receiver and writer terms at one local simulated-effect
commit boundary. It remains one host and one file. Copying the file to a
second receiver cannot prove that all acknowledged effects reached that
receiver, and a second file cannot atomically fence the old receiver. The
next step must replace the local decision and effect sink with one quorum
transaction authority, then run two separate receiver processes against it.

## Chosen model for the next offline slice

Use an explicitly configured etcd v3 cluster as both the linearizable
authority and the *only* simulated effect sink. For one fixed scope, keys
hold immutable genesis, current receiver term and ID, current writer term and
ID, and an immutable value for each operation ID. No local effect is
acknowledged; the local GRP1/GFE1 files are migration evidence only and are
never treated as a second authority. This avoids an unsolved cross-store
atomicity claim. It does not make a real venue or order endpoint transactional
with etcd.

The cluster identity, genesis value and genesis create-revision are pinned on
initialization. Every mutating transaction compares both genesis value and
create-revision; recovery and failure branches validate them too. No code
path deletes keys or recreates a missing namespace. Each actor durably keeps
its highest observed term and etcd revision and refuses a lower recovered
state. This is only a local rollback alarm: a fresh actor without that record
cannot detect a same-cluster snapshot rollback. Such restore remains an
operator-controlled recovery event requiring a new namespace, an external
monotonic witness or explicit reconciliation before any actor resumes. Until
that operational control exists, the design does not claim rollback-safe
production fencing. A caller cannot infer success from a
transport ACK, watch event, cached state, or a serializable (stale) read.

## Atomic operations

All changes use one etcd KV transaction. Initialization compares genesis
VERSION=0 and creates genesis plus both zero-term states. Promotion compares
genesis and the exact current receiver state (or its revision) and atomically
puts the next receiver term and ID plus an immutable result for a unique
grant request ID. Writer grant does the same on the writer key.
Both reject zero IDs, mismatched scope, stale expected term and overflow.

An effect transaction compares genesis, the exact current receiver and writer
states and operation-key VERSION=0, then puts the full bounded payload under
the operation ID. If the transaction fails, its failure branch reads genesis,
both states and the operation key in the same transaction. The client checks
the Txn result and exact response count/types/values at that one revision,
then classifies stale terms as Fenced, equal prior payload as Replay or
different prior payload as Conflict. Missing, duplicate or malformed response
fields return Unavailable. A missing operation with current terms after a
failed transaction is retried with a bounded attempt count; uncertainty
returns Unavailable. There is no success ACK until `succeeded=true` and the
validated transaction response confirms the expected put. A lost ACK is
reconciled by the same ID and payload, while
the exact terms are still valid; after promotion, only the new token can
replay. Operation IDs and payloads are immutable across both terms.

Receiver promotion needs no copied effect prefix because every acknowledged
simulated effect is already in the same quorum store. A candidate first gets
a linearizable Range revision, then paginates operation keys at that fixed
revision. It rejects compaction, missing pages, malformed records or a
changed genesis and restarts the snapshot. Sorting immutable operation keys
by their `mod_revision` gives the exact acknowledged commit order; revisions
are increasing but need not be consecutive because grants also consume
revisions. The candidate verifies the full bounded set before serving and
must not import a lagging local GFE1 file as authority. The
existing GRP1 requirement remains for the separate local-file experiment.

## Client and failure contract

The network client has fixed request sizes, deadlines, TLS peer validation,
explicit credentials and no hidden retry of a non-idempotent grant. A grant
timeout is uncertain; read the immutable result keyed by the same unique
request ID before attempting the same compare-and-grant again. Current state
alone cannot prove whether a timed-out grant committed before a later grant.
An effect timeout is uncertain; retry the same operation ID and
payload only after checking current terms. Losing quorum, invalid TLS,
unsupported response shape, a mismatched cluster ID, malformed numeric
encoding, or incomplete response returns Unavailable and stops new effects.
The authority client runs on a worker, outside the business hot path.

First implement the transaction state machine against an injected transport
and a deterministic transactional fake. Then integrate a real etcd v3 client
and run a local three-member cluster with two receiver processes and two
writer processes. Use the public v3 API and pin the supported etcd release.
The client must not use Watch as a commit or fencing decision. The final
cross-host exercise on independent macOS/Linux hosts is deferred until the
user reports those hosts ready.

## Required fault tests

- Two receiver processes race promotion; only one term advances. The old
  receiver continues running but cannot commit a new effect or replay an old
  one after promotion.
- Two writer processes race grant; stale writer is fenced before dedupe.
- Quorum loss before/after transaction commit, request timeout and response
  loss return no false success; recovery observes one effect and same-ID
  replay, or no effect and one eventual apply.
- Changed payload conflicts; duplicate request and cross-term replay never
  produce a second operation key.
- Missing namespace, deleted or replaced genesis, cluster identity change,
  stale read, invalid TLS and malformed responses fail closed.
- Restart both receiver processes. Confirm the exact ordered effect set from
  the quorum store and no dependence on a copied local file.
- Local macOS Debug/Release, exact-head hosted Linux/macOS Debug/Release,
  independent review and post-merge main CI pass. Independent physical-host
  execution remains deferred.

## Alternatives and boundaries

Two local GFE1 files plus file copy are rejected: no cross-host atomic
fencing or prefix guarantee. An etcd lease/watch alone is rejected: expiry
or watch delivery is not an effect-commit fence. External effect storage
separate from etcd is not covered by this design; it needs a receiver that
atomically enforces both terms at its own durable side-effect boundary, plus
replication/reconciliation of every acknowledged effect.

The etcd contract relied on here is the official v3 KV strict-serializability
and durability guarantee and the v3 transaction API:

- https://etcd.io/docs/v3.6/learning/api_guarantees/
- https://etcd.io/docs/v3.6/dev-guide/api_reference_v3/
- https://etcd.io/docs/v3.6/dev-guide/api_grpc_gateway/
