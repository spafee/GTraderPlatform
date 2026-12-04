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

The current incremental owner-state work adds a fixed-capacity cancel request/confirmation transition to `PreallocatedRiskOmsV1`: cancel confirmation must match the current external residual; exact replay is idempotent; conflicts fail closed; confirmed cancelled lots remain reserved for late fills and are consumed consistently with the existing OMS model. This is a volatile simulation projection only. It is not yet connected to worker-produced cancel credentials or durable recovery and therefore does not complete the cancel path.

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
