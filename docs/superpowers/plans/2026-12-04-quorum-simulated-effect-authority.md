# Quorum simulated effect authority implementation plan

**Spec:** `docs/superpowers/specs/2026-12-04-quorum-simulated-effect-authority-design.md`

**Goal:** Two receiver processes and two writer processes can fail over while
one quorum-backed store atomically fences both terms and commits every
simulated effect exactly once by operation ID. This is offline simulation;
independent physical-host validation is deferred.

## Task 1: Fixed transaction contract and state machine

Add an internal Runtime interface for Init, ReceiverGrant, WriterGrant,
Submit, ReconcileGrant and Snapshot. Use a typed scope, two distinct tokens,
unique grant request IDs, bounded operation IDs/payloads and fail-closed
result types. Separate transactional request/response validation from network
transport. Tests first: race grants, stale tokens before dedupe, payload
conflict, lost response, malformed result, genesis replacement and revision
regression. Keep all calls on a worker, not the business hot path.

## Task 2: Deterministic transactional backend

Implement an injected in-memory backend modeling etcd v3 Txn compare,
success/failure operations and revisions, with exact response shapes and
fault injection before/after commit. Run separate receiver/writer processes
through a local test server or a shared deterministic event loop. Prove that
loss of authority produces no success ACK and that the full effect set is
stable under both term rotations. This backend is only a protocol test, not
cross-host proof.

## Task 3: Real quorum transport

Integrate a pinned etcd v3 client with TLS, deadlines, cluster ID validation,
strict response parsing and explicit credentials. No stale/serializable read
for grant or effect decisions; no Watch as commit proof. Start a local
three-member cluster in an opt-in integration test and exercise two separate
receiver and writer processes, leader stop, quorum loss, response loss,
restart, term races and effect reconciliation. Inspect the official etcd v3
API shape while coding; never infer a protocol field from memory.

## Task 4: Exact snapshot, migration and delivery

Read an effect snapshot at one captured linearizable revision, paginate at
that revision, sort by effect `mod_revision`, reject compaction/incomplete
pages and validate genesis and high-water records. Define one-way migration
from GFE1 v2 without claiming atomic cutover or silently resuming old
tokens. Update ADR-0021, the remote example, operator setup and rollback
procedure. Run local Debug/Release, exact-head hosted Linux/macOS
Debug/Release, independent code review, merge and post-merge main CI.

## Explicit remaining boundary

The quorum store is the only simulated effect sink. No real venue, broker,
OMS or other external effect becomes atomic with it. Cross-host physical
exercise remains deferred until the user reports independent hosts ready.
