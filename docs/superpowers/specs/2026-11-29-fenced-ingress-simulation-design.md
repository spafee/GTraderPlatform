# Offline fenced Ingress durable commit integration

## Intent and boundary

Issue #4 asks for the existing offline ownership/epoch simulator to exercise
one real consumer. `SimulatedEpochFenceV1` currently atomically orders grants
and effects in its own local log. `ExecutionIngressJournal::commit_durable()`
is a real existing GTW6 consumer but has no fence-token parameter. Checking
a token before and after a separate WAL append leaves a race in which a stale
owner can write. This slice adds an explicitly simulated two-log protocol
that holds the simulator's serialized authority decision while the existing
Ingress Journal commits one economic report.

This is **not** distributed HA or a live Ingress adapter. Both logs are local
files; `flock` does not become cross-host linearizable authority. A real
deployment would require a separately specified remote authority and an
effect receiver that atomically compares the fence with its own durable
side effect. No production Gateway, venue ACK, order, WAL deletion, source
rollover, or live leader election is authorized here.

## Scope and safety contract

The simulation covers exactly one fixed `IngressStreamV1` including its
source epoch, one normalized absolute WAL pathname and its device/inode,
one configured first producer sequence, and one simulator scope
`(tenant, producer, partition)`. A token's simulator term is the ownership
term, distinct from the Ingress source epoch. Before any adapter grant, a
new binding frame in the simulator log durably records that complete source
binding. On recovery, the adapter requires an exact match. A legacy V1 log
with grants or effects but no binding is unavailable to this adapter; an
empty ungranted legacy log may acquire its first binding. Existing generic
`grant()`/`submit()` behavior remains compatible. Source epoch rollover
requires a separate design and a new durable authority log with explicit
lineage; this adapter rejects rollover and never reuses an operation ID in
the same simulator log. The adapter rejects symlink paths and different
hard-link aliases even if they resolve to the same inode.

Use the report's `producer_sequence` as operation ID. Bind the simulator
payload to a fixed-version canonical little-endian encoding of the complete
`TradeReportV1` plus the already-durable source binding fingerprint.
Do not hash or serialize C++ padding. The payload fits the simulator's
1–1024 byte limit. A repeated ID with different fields is `Conflict` before
calling Ingress. A mismatched scope, source epoch or file identity is
unavailable and cannot produce a durable ACK.

The new method on the **simulation library only** accepts a durable-effect
callback. It takes the same fresh-descriptor local lock and reloads current
term as `submit()`. Under that lock it validates token, durable source
binding, scope, operation ID and full payload. For a new simulator effect,
the adapter first inspects the current WAL: if this exact report is already
durable from a WAL-only uncertain window, it uses the read-only proof; if
the configured next sequence is available, it invokes the callback for the
actual Ingress commit; any other sequence fails closed. The callback may
return success only when `commit_durable()` returned an exact durable or
replay result and the WAL identity and observed byte cut remain valid. The
simulator appends and syncs its own effect frame **after** that callback
succeeds. The adapter then revalidates the WAL path, identity and exact byte
cut before returning `Applied`. A rename or replacement in the injected
callback-to-effect window therefore returns unavailable even if the effect
frame survived; recovery must reconcile that frame with the WAL. A
noncooperating rename after the final check is outside this two-file
simulation's atomic guarantee. Otherwise the adapter returns unavailable,
with no success ACK.

A prior matching simulator effect takes a different path: it performs a
**read-only exact durable-report verification** on the current Ingress WAL
and returns Replay only if that proof succeeds. It must never call
`commit_durable()` to recreate a missing report. Add a read-only Journal
query using its recovered pending report or applied fact plus current WAL
cut/path checks; do not infer presence from device/inode or sequence alone.
An in-place truncation after both logs committed must therefore fail closed.
The callback must not reenter the simulator or call grant. Exceptions are
caught as uncertain/unavailable; no success is inferred from them.

The two files are not one atomic transaction. If the Ingress commit survives
but the simulator effect append fails or its sync is uncertain, no ACK is
returned. A later owner may acquire a new term before the missing effect
frame is reconciled. Recovery opens the exact original WAL identity; if
the simulator has no matching effect, it retries the report's Ingress
idempotency key and then completes the simulator effect. If the simulator
already has the effect, it uses the read-only WAL proof. A missing, replaced,
in-place truncated or corrupt WAL is unavailable even if the simulator
effect record survived. If simulator recovery is corrupt or its path identity
changes, Ingress is never called. No repair silently skips a complete
corrupt frame.

The adapter never calls `apply_committed()` before the durable boundary is
settled. The first `commit_durable()` leaves a pending report; the caller
separately runs `apply_committed()` or a verified restart/recovery before
submitting a different report. For a genuinely new WAL report, the adapter
preflights exact next sequence: the configured first sequence when the WAL
is empty, otherwise durable sequence plus one. This avoids asking Ingress
to write a `.gap` sidecar for a rejected operation. A report already durable
in the WAL is handled by the read-only proof, even when the simulator effect
frame is absent. `BusinessApplied` remains a separate existing Ingress action and
must not be reported by this adapter merely because the simulator effect
record exists. A recovered Ingress `Replay` with `AckLevel::BusinessApplied`
is only evidence of an already durable report; the adapter's own success is
still at the durable-commit level. It does not create Gateway or Outbox send
eligibility.

The existing Ingress Journal holds an exclusive writer lock for its object
lifetime. A new logical owner cannot open the same WAL while the old owner
still holds that descriptor, even after the simulator term changes. In the
handoff tests, a stale old owner may attempt and be fenced while its Journal
is alive; the new owner sees `WriterBusy`/unavailable until the old Journal
is closed or its process exits, then opens the same WAL identity and
reconciles. This slice proves stale-write safety, not bounded failover
liveness or remote eviction.

## Implementation shape

- Keep the existing `SimulatedEpochFenceV1::submit()` behavior and tests.
  Add a versioned source-binding frame and one separately named offline
  method that orders a validated callback under the same lock. Refactor only
  the shared lock/load/check/append logic needed to avoid divergent token
  checks. The callback result is explicit; callback failure cannot append
  an effect frame. A nonreentrant test hook after the Ingress callback and
  before effect append supports deterministic pause/crash tests. Do not add
  a generic production fencing interface or wire this into normal Ingress.
- Add `FencedIngressSimulationV1` in a simulation-only target depending on
  `gtrader_fencing_sim` and `gtrader_execution_ingress`. It validates the
  fixed stream, canonical path, durable simulator source binding and expected
  WAL identity, encodes the complete report, invokes
  `ExecutionIngressJournal::commit_durable()` under the simulator operation
  only for a new effect, and maps only exact durable/replay outcomes to
  success. An uncertain consumer or simulator write closes this adapter to
  further calls until explicit recovery; a simple stale-token rejection
  does not poison the shared authority.
- Preserve GTW6 bytes, source registry, manifest, Ledger, OMS, Risk and
  retirement code. Keep test fixtures and all writes in temporary files.
  No production target should depend on the simulation-only target.

## Deterministic acceptance

1. Two logical owners receive successive terms. After reassignment, the
   old token fails before the Ingress callback, does not change WAL bytes or
   `last_durable_sequence`, and never returns a durable ACK. While the old
   Journal holds its writer lock, the successor reports unavailable; after
   old-owner close/exit, the new token reopens the same WAL identity and
   commits a fresh report after the earlier pending report is separately
   applied or recovered. A repeated exact report replays without a second
   economic fact; same operation ID with changed payload conflicts.
2. Race one old-owner commit with reassignment under a controlled pause:
   if both the Ingress commit and simulator effect sync succeed first, that
   effect precedes the new term; if the new grant commits first, the old
   callback is not entered. If only the WAL commit survives, no ACK is
   returned and the new owner reconciles it. No outcome lets a stale token
   write after the durable new term. Avoid sleeps as the deciding condition;
   use barriers and observable phases.
3. Inject failure before Ingress fsync, after Ingress durable commit but
   before simulator effect sync, and after uncertain simulator sync. Restart
   both components and retry with the new owner. Prove no false ACK, exact
   report replay or fail-closed unavailable, one economic fact at most,
   and no skipped complete corrupt frame. Include ACK loss after both logs
   are durable, partial/torn writes, source path replacement, same-inode WAL
   truncation after a committed simulator effect, WAL path replacement in
   the callback-to-effect pause, and simulator path replacement.
4. Verify source epoch, scope, payload, configured first/next sequence and
   WAL path/identity mismatches reject before Ingress or gap-sidecar writes.
   Test callback failure and throw without a
   success ACK. Confirm `BusinessApplied` remains separate and is not
   inferred from `DurableCommitted`.
5. Run affected local Debug/Release tests and full CTest, independent review,
   then exact-head Ubuntu/macOS Debug/Release CI. Integrate only after the
   updated PR HEAD is green, and require post-merge main CI. Preserve the
   existing simulator and Ingress tests as regressions.

## Evidence and unresolved production boundary

Record the simulator log's term/effect count, exact Ingress WAL identity and
durable sequence, ACK level, test fault point, restart outcome and precise
SHA/CI links. The positive tests prove only this local two-log simulation.
They do not prove a remote stale writer can be fenced at every external
effect endpoint, nor that two independent files have atomic commit or zero
RPO. A real cross-host design still needs a linearizable authority, atomic
receiver compare-and-effect, producer termination and external venue
protocols, and a physical WAL retention policy. Issue #4 stays open.

## Builder decisions

Choose small C++20 result types and a callback signature that cannot report
success without an actual durable/replay Ingress result. Keep the simulator
and adapter names visibly `Simulated`. Make all fault hooks deterministic
and nonreentrant. Keep source/production namespaces distinct if that helps
prevent accidental use. Do not loosen existing checks or alter the normal
Ingress journal's public write semantics to make the test pass.
