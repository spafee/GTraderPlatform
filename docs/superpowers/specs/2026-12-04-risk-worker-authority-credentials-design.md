# Risk worker authority credentials

## Intent

Move durable Risk evidence reads off the owner thread without allowing a worker's stale scan to become an economic fact after its source or authorization has changed. The existing fill bridge proves the source cut and route binding, but cancel, correction, and query paths still perform storage discovery synchronously or lack an owner-memory transition.

## Goals

- Keep all path identity checks, WAL scans, checksums, durable lookups, and waits on background storage workers.
- Publish only fixed-size values through the existing bounded completion path.
- Bind each credential to a unique event identity, source stream and file identity, source cut, scope, execution identity, authorization identity, and authority generation.
- Let the owner reject credentials after revocation, source replacement, wrong epoch, duplicate/conflicting event, or out-of-order cut using bounded in-memory work only.
- Preserve current durable Risk and OMS ledgers as recovery authorities; owner-memory transitions are volatile projections and never ACK a venue or durable commit.
- Keep fills, cancellations, corrections, and read-only queries semantically distinct. A query credential cannot mutate liability; a cancellation or correction needs an explicitly prepared fixed-capacity owner transition before it can be applied.

## Non-goals

- Real venue access, production trading, production deployment, external ACKs, or cross-host HA claims.
- Making the existing map-backed durable Risk/OMS implementations owner-thread safe.
- Treating a cached CRC or a previously valid scan as permanently valid.
- Silently accepting unknown, stale, or partially classified evidence.

## Constraints

- C++20/23 codebase, macOS and Linux support, bounded memory, no blocking owner operations.
- Simulation/offline only. Keep PR Draft and retain CI/review gates.
- Existing Issue #4 requirements remain authoritative: exact source/epoch/cut binding, fail-closed revocation, bounded backpressure, deterministic recovery, and no duplicate economic effect.
- Independent physical macOS/Linux host checks are deferred by the user; repository CI remains required.

## Design

Introduce a worker-produced `RiskEvidenceCredentialV1` as a fixed-size, non-serializable value. Its private constructor is available only to the background evidence resolver. It contains an operation kind, unique event ID, source stream and file identity, classified cut, authority generation, risk/OMS authorization tuple, and a fixed-size payload for the operation. Dynamic strings, vectors, journal references, and callbacks never cross to the owner.

The owner publishes a monotonically increasing authority generation through an atomic fence keyed by `(tenant, producer, partition, epoch, device, inode, manifest_generation, registry_cut_version)`. Replacing the file, changing stream epoch, changing the manifest or registry cut, restarting recovery, or withdrawing the route authorization advances the generation on the owner thread. Generation exhaustion is terminal and fail-closed.

The worker captures the generation before scanning, validates durable source and route authority, then revalidates both the durable cut and generation after the scan. It publishes the credential or a revocation notice through the same ordered SPSC completion stream. Durable authority changes made by the worker must be announced before they are treated as effective; the queue order is their linearization order. The owner processes revocation notices and credentials serially on its event-loop thread. A credential already applied before a later revocation notice is ordered before that revocation; a credential after the notice carries the new generation. External changes that cannot participate in this ordering remain unavailable and cannot authorize owner application. The owner compares the credential generation with its current generation in the same owner-thread operation immediately before mutating state; no other thread may advance the owner generation.

The first implementation slice must identify the current owner call paths and integrate the fence at every authority revocation point for one complete operation. It must not add a decorative generation field that is never changed. Use `runtime::CompletionPortV1` in `OwnerDurableSimulationLoopV1` for ordered delivery and the existing fixed-capacity `OwnedIngressBridgeV1` protocol for bounded transfer. The fixed-size credential layout contains operation kind, source tuple, classified cut, authority generation, event ID, and a typed fixed-size payload (fill: `BoundTradeV1`; cancel/correction only after owner storage exists). Cancel/correction remain blocked from owner application until fixed-capacity Risk and OMS transitions and durable recovery semantics are implemented. A query credential may report a validated snapshot but does not satisfy the economic-transition acceptance item.

The current incremental owner-state work adds a fixed-capacity cancel request/confirmation transition to `PreallocatedRiskOmsV1`: cancel confirmation must match the current external residual; exact replay is idempotent; conflicts fail closed; confirmed cancelled lots remain reserved for late fills and are consumed consistently with the existing OMS model. A live worker completion and ordered owner projection path now exists. Startup recovery also carries cancel events through `AsyncIngressWorkerV1`, `AsyncPartitionStorageOwnerV1`, and `CausalRecoveryV1`, with exact source prefixes and fail-closed verifier callbacks. `DurableQuantityRiskLedgerV1::verified_cancel_binding` supplies the concrete durable Ingress/Risk/OMS lookup. These are simulation/offline pathways; production callers have not yet wired their durable Risk and OMS instances into the callbacks, and queue-full retry/revocation behavior remains to be verified at caller level. The cancel path is therefore still incomplete as an end-to-end Issue acceptance item.

## Failure behavior

- Stale/revoked credential: reject without changing Risk, OMS, or applied cut.
- Duplicate exact credential: report replay; duplicate ID with different content: fault closed.
- Wrong source, file identity, epoch, scope, or authority tuple: reject without storage access.
- Full bounded queue: backpressure; preserve worker-side durable evidence for later rediscovery.
- Worker failure or uncertain durable state: do not publish an applicable credential; recover from journals.
- Restart: discard volatile credentials and reconstruct state from existing durable journals before new owner admission.

## Verification

Regression coverage must include revocation during scan and during handoff, source replacement/truncation, queue full, exact duplicate, conflicting duplicate, reordering, old epoch, restart/recovery, and proof that owner rejection does not access storage or mutate economic state. Linux TID syscall trace covers each newly enabled owner operation; macOS/Linux Debug and Release CI must pass on the exact PR head. Existing baseline timeouts and independent-host omissions remain explicit.

## Implementation decisions

- A credential is a one-operation capability, not a cached authorization to rescan or send.
- Authority generation is source scoped and monotonic; exhaustion is terminal/fail-closed.
- Persistent durable ledgers remain the recovery authorities; credentials are volatile and are never persisted as economic facts.
- The feature is staged by operation only when each operation's owner transition and recovery semantics are complete.

## Cancel ordering and recovery decisions (Milestone B)

- A cancel confirmation already occupies the same Ingress producer sequence and WAL as fills and classified non-economic events. Its credential must carry the validated `(stream, file identity, classified prefix)` for that sequence. It must not use an independent Risk/OMS scan order as an owner cut.
- Cancellation and fill credentials use the existing single-producer `OwnedIngressBridgeV1` queue. The owner projection accepts exactly the next classified source sequence. A cancel at sequence `N` cannot apply while `N-1` is missing, and a later fill cannot pass an unapplied cancel at `N`. Separate producer queues are prohibited unless a future design supplies a durable coordinated sequence.
- The credential is emitted only after the Ingress cancel fact and its Risk and OMS durable bindings have converged and the worker revalidates source file identity, registry/manifest authority, and the same classified cut. Discovery alone is not sufficient.
- A full bridge queue is backpressure: the worker retains the immutable credential and retries that same value before scanning or publishing a later source sequence. It must not mark the source prefix owner-applied. If the worker stops or restarts, it discards volatile credentials; startup recovery replays the durable Ingress prefix and reconciles Risk/OMS bindings into a fresh fixed-capacity owner projection before opening admission.
- The source-scoped generation is shared with the Ingress fill fence because both operations use the same `(tenant, producer, partition, epoch, device, inode, manifest, registry cut)` authority. Any source replacement or authorization revocation invalidates both credential kinds. A cancel credential after a revocation must be rescanned and issued under the newly established generation.
- Until startup reconstruction can prove an exact common classified prefix and Risk/OMS convergence, the owner projection remains unavailable. The volatile cancel state is never treated as a recovery authority or as proof that a durable cancel is complete.

## Recovery boundary for a classified correction

The durable Risk lookup returns the first complete Ingress prefix covering the
verified correction. A classification marker written after later raw events can
close a gap and make multiple events visible at the same boundary. This
boundary is reconstructed from the WAL on restart and remains stable across
later appends. Recovery must preserve that group when interleaving with GRC2
commands. It must never invent a separately complete cut at a correction's raw
sequence inside the group.

The single-source GRC2 restart path replays all events in a shared boundary
in raw producer order. The owner holds the applied cut until the final event
at that boundary. GRC2 commands must reference an exact complete boundary,
including its recorded byte offset and checksum. An interior event has no
command cut. The worker supplies durable Risk and OMS evidence and rechecks
it before activation and subsequent work. The owner checks the Risk token
against the original execution before applying the correction. Position query and settlement publication bind correction evidence
in addition to the complete Ingress boundary.

The durable recovery factory opens one shared Risk and OMS writer for both
cancel and correction verification. It recovers each configured GTC2 journal
using the file identity from its GTR2 checkpoint, matches the exact correction
record, and requires the configured pairs to cover the applied Risk records.
It releases sibling Ingress writer locks after bootstrapping Risk, retaining
the active Ingress borrow and correction handles needed by that worker.

## GRC2 Position Query Slice (2026-12-05)

`Grc2CommitGateV1::query_position` is a read-only, owner-thread query over a
single configured Ingress source and its GRC2 command prefix. A returned value
binds the position to the exact applied Ingress cut, GRC2 identity, frozen
GRC1 predecessor, and owner-observed GRC2 prefix. The query is unavailable
when the storage owner is unhealthy, an accepted GRC2 command is pending, the
requested applied cut is stale, or the position has no recorded source event.
Unknown position is distinct from a numeric zero.

This API reports an as-of snapshot for one source chain. A durable
unclassified ingress event hides the query even though the prior applied
prefix remains a historical boundary. Linux TID tracing with an injected `/dev/null`
negative control is required for the new owner query window.

Results with no corrections identify their scope as `SingleIngressGrc2Prefix`.
Consumers must not treat it as a complete tenant/account Position across the
registered source manifest. A future cross-source query requires a versioned
combined source/correction cut and must remain unavailable until that protocol
is implemented and recovered.

The recovered query also supports `SingleIngressGrc2WithVerifiedCorrections`.
Its immutable correction list names each event, the original Risk token and
OMS command, the first complete source boundary, and the checked GTC2, GTR2,
OMS and Risk file prefixes. Only the durable recovery factory can authorize
publication. The worker reopens the journals for each recovery and
revalidates the evidence before activation and when handling new work. The owner publishes the list only
after replay has applied every correction and the final Ingress and GRC2
cuts agree. Snapshot reads copy the shared proof without file I/O. A volatile
or uncertified correction still makes the query unavailable, as does an
observed authority revocation. The scope covers one recovered source and
does not claim cross-source completeness.

Linux CI traces the successful recovered query on the owner TID. The fixture
requires a successful GTC2 sync on a different TID during the same recovery
and injects a `/dev/null` open as a negative control. The opt-in
`GTRADER_REPORT_CORRECTED_QUERY_LATENCY=1` measurement reports local owner
query P50, P99 and P99.9. Its timed interval is one query call, outside
journal recovery, synchronization and network work.

GRC2 Settlement capture takes the same immutable proof list and recovers
route evidence using the fill's raw producer sequence and its first complete
Ingress boundary. It independently folds verified corrections into the
original fills and compares the resulting balances with owner state. The
batch carries only actual classified boundaries. Corrected GSI2 payloads
record the sparse sequence/offset/checksum table, each correction revision,
and the exact journal prefixes behind its proof. The reader preserves older
uncorrected receipts in the same inbox, requires fixed historical source
and route cuts, and reconstructs effective quantities and prices after
restart. The consumer acknowledges only an fsynced receipt and returns
the recorded cut on replay.

## Manifest-wide offline Position and Settlement read

The verified GPC2 read returns the Position quantities and exact file cuts
for the manifest, source registry, each Ingress WAL, its optional correction
and recovery pair, and OMS. A consumer can distinguish absent position from
a recorded zero. Settlement uses this same verified checkpoint and compares
the effective execution lines with its quantities. The checkpoint writer
compares file fingerprints with the bytes used to rebuild Position. Changed
evidence makes a new read unavailable. The GPC2 disk layout stays the same.
This manifest-wide read uses the offline checkpoint path. GRC2 owner
queries retain their configured single-source scope.
