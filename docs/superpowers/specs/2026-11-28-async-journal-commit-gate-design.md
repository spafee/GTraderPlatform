# Async Risk/OMS journal and commit gate V1

## Intent

Issue #73 requires the owner hot-path thread to request durability
without performing file I/O or synchronously waiting for fsync. No
irreversible simulated send can be eligible until a durable commit ACK
has been matched to the exact command and the in-memory Risk/OMS
transition has been applied. This design extends the merged
`InMemoryPartitionExecutorV1` and `PreallocatedRiskOmsV1` simulation.
It is limited to external holds in one tenant/partition and sends only
through a simulated Gateway after durable Outbox handoff.

## Authority and phases

The canonical business command is `RiskOmsCommandV1`; this design
adds no Order/Execution/Position domain type. A local versioned
command journal owns durability of ordered commands and first results.
`PreallocatedRiskOmsV1` owns volatile economic balances, rebuilt only
from the journal's verified committed prefix plus identical preload
configuration. The existing GRK1/OMJ1 files remain intact and separate:
this first adapter neither writes them nor claims cross-format replay
parity. Migrating old durable authorities requires a later explicit
cutover and compatibility test.

The gate exposes distinct states:

1. `TransportAccepted`: the bounded hot-to-worker ring accepted a
   request. This has no durability or send authority.
2. `DurableCommitted`: the worker wrote a complete versioned frame and
   the real file fsync succeeded, then published an ACK on a worker-to-
   owner ring. An ACK must contain the exact partition, sequence,
   command fingerprint, prepared business status, prospective token
   and committed byte cut.
3. `BusinessApplied`: the owner verified that ACK against its sole
   pending request and applied the prepared Risk/OMS transition without
   mutation failure. This permits a **nonblocking request** for a
   durable Outbox Ready record, but is not itself Gateway send authority.
4. `VenueAcknowledged`: only a distinct simulated Gateway response
   may supply this phase; neither the journal nor gate synthesizes it.

The owner has at most one pending economic command per partition.
While it is pending, a new command gets bounded `Busy`/backpressure;
the gate never applies it speculatively. The owner does not wait for the
worker in `submit` or `poll_ack`. An ACK with a wrong identity,
unexpected sequence or stale prepared generation latches the gate
fail-closed, never producing Outbox eligibility. A business rejection
with valid command IDs is journaled and applied to the volatile receipt
table after ACK; it does not reserve lots or become send-eligible.
Only a `Ready` preparation or a recordable business rejection enters
the journal. `WrongThread`, `Unsealed`, `Backpressure`,
`StalePrepared`, `Replay`, and `IdempotencyConflict` append no new
frame. `PreallocatedRiskOmsV1` exposes read-only prepared
`recordable()` and `prospective_token()` accessors; the gate passes
those values to the worker. After an exact ACK, it requires the final
applied status and token to match the prepared values before publishing
an Outbox eligibility cut.
The caller cannot bypass the gate and use the underlying state as an
external-send proof; an Outbox adapter must require the gate's typed
verified cut rather than a plain admission token.

`InMemoryPartitionExecutorV1::drain_one` cannot express retryable
prepare failure: returning false faults the partition, and its void
commit callback always consumes the head. A new V2 transition contract
adds `Ready / RetryLater / Fatal` prepare outcomes. `RetryLater`
retains the head without fault; `Fatal` retains it and latches a fault.
For a recordable economic command, the V2 prepare callback obtains
an unpublished request-ring slot and a Risk/OMS preparation. If the
gate is Busy or the ring has no slot, it returns RetryLater. Its
noexcept commit callback publishes the already reserved request slot
infallibly, with **no** economic apply before ACK. The V1 contract
remains unchanged for existing callers.

## Worker and journal

`AsyncRiskOmsJournalWorkerV1` owns its thread, file descriptor and all
filesystem calls. Startup and recovery finish before the owner begins
submitting. A fixed SPSC request ring and a fixed SPSC ACK ring are
allocated before start; request/ACK publication uses release/acquire
ordering. The hot owner calls nonblocking `try_submit` and `try_poll`;
the worker may wait outside the hot path. Queue saturation returns
Backpressure with no hidden acceptance. Worker failure latches the
journal and produces an error completion where possible; if completion
cannot be delivered, the gate stays pending and cannot send.
The worker ring can hold multiple direct requests in its unit tests;
the partition gate limits its own economic requests to one pending.
Ring-full and ACK-full fault tests use the direct worker interface with
a paused worker/owner. Gate tests exercise Busy and delayed ACK.
Shutdown/join is a control-plane operation outside the hot-path scope.

The new GRC1 frame uses explicit big-endian fields, not native C++
layout: magic, frame length, version, configured partition/epoch and
preload fingerprint, monotonic journal sequence, full
`RiskOmsCommandV1` payload, expected prepared business status,
prospective admission token (zero for rejection), CRC-32, and commit
marker.

The V1 frame is 188 bytes: `GRC1` (4), length (4), version (2),
record type (2), partition/epoch/fingerprint/sequence (four 8-byte
integers), then fifteen 8-byte command fields in this order:
Risk command ID, OMS command ID, intent ID, tenant, account, book,
venue, instrument, side, signed limit-price ticks as its 64-bit bit
pattern, open lots, asserted Risk token, order ID, order revision,
reservation ID. Prepared status and prospective token are each 8
bytes, followed by CRC-32 over the preceding 180 bytes and the
4-byte commit marker. Reserved status/type values fail decode. An
`Invalid` prepared rejection may preserve an invalid one-byte side
value for exact first-result replay; other statuses require Buy/Sell
(or zero only where `Invalid` is expected).
The fingerprint is a deterministic hash of the ordered preload scopes
and orders, table capacities, partition/epoch and first token; callers
cannot provide an unchecked arbitrary fingerprint as proof of preload
equivalence.

As with the existing GTW/GRK/OMJ pattern,
a full frame is written then fsynced; directory creation is synced;
open descriptor and named path identity are checked before and after
sync. A failed or uncertain write/fsync/path check yields no durable
ACK and closes the writer. Complete corrupt/version/identity-mismatched
frames fail recovery closed; an incomplete final frame is truncated
and synced before use. An ACK can be lost even if the frame survived:
the caller must reopen/replay instead of treating a timeout as proof
of either success or failure.

The preload fingerprint covers ordered Risk scope limits, OMS orders,
all fixed table capacities, partition/epoch, and first token. It is a
non-cryptographic mismatch detector, not an authentication proof.
Recovery rejects a different fingerprint. The worker verifies frames
on its background thread and hands at most the configured receipt
capacity of verified in-memory records to the owner during startup;
the owner seals its Risk/OMS state and replays them in order before
enabling submission. The worker never invokes owner-bound
`prepare/apply`, and the owner never reads the WAL file. Replaying a
frame recomputes prepared status and token, then the final result, and
requires exact equality with the stored status/token before moving to
the next frame. A mismatch leaves the partition unavailable. The gate
requires a pristine sealed Risk/OMS instance before replay; a matching
preload fingerprint alone cannot authorize a pre-applied unjournaled
admission or hold. It pins the worker's startup file device/inode before
accepting any fresh ACK.
No send eligibility is restored by replay alone: the Outbox state and
external session must be separately reconciled. Crash after fsync but
before ACK is replay-safe; retry with the same IDs returns the first
result. A complete frame that is durable but cannot be BusinessApplied
leaves the partition unavailable for new external sends.

## Test and integration sequence

The first small PR adds V2 retryable partition draining and the
prepared-state accessors, with no journal or Gateway call. The second
PR implements the bounded asynchronous worker, GRC1 frame, verified
recovery and fault injection. The third adds `CommitGateV1` and an
offline test proving:
TransportAccepted cannot send; a delayed or missing ACK cannot send;
matching durable ACK then BusinessApplied yields only an Outbox
eligibility cut; wrong ACK, stale generation, writer failure, Busy and
duplicate command fail closed. Tests inject a
guarded storage port and capture the owner thread ID; supported
thread-level syscall tracing is then run separately on the integrated
simulator to distinguish worker file calls from owner calls.

The fourth P0-3 PR connects that cut to a **background** EMS/Outbox
worker and a separate simulated Gateway/network worker. The owner
only publishes a fixed request containing the verified GRC1 cut,
business-applied receipt and proposed route fields; it performs no
source/path checks, Outbox append, fsync or Gateway I/O. The Outbox
worker independently opens/rechecks GRC1's exact durable cut and the
same GQD1 candidate, GRF1 reference and source evidence as the
existing type-4 path, then writes a new versioned Ready kind binding
the GRC1 command and route. Legacy kind behavior remains readable.
The current `RoutePlannerV1::plan` writes the old Risk binding, and
the current `enqueue_decision_bound/claim_decision_bound` require
old durable Risk/OMS authorities; the new GRC1 path must call neither.
It uses the canonical `RoutePlanV1` value and verifies scope,
quantity, Risk token, OMS hold and provenance against GRC1 plus the
owner's business-applied receipt. This is an explicit new Outbox
binding, not a second Order/Execution/Position schema.

The new binding has its own `GRO2` file so existing `GRO1` recovery
and all four old kinds stay byte-for-byte compatible. `GRO2` uses
fixed 404-byte frames: magic `GRO2` (4), length (4), version (2),
kind Ready=1 or Unknown=2 (2), forty-eight big-endian 64-bit fields,
CRC-32 over the preceding 396 bytes (4), and `COMT` marker (4).
Ready fields 0–12 are the canonical `RoutePlanV1` values in declaration
order; 13–23 bind GRC1 partition, epoch, preload fingerprint, sequence,
byte cut, device, inode, frame CRC, prefix CRC, Risk command ID and OMS
command ID. Fields 24–28 bind GQD1 device, inode, record index, frame
CRC and candidate receipt fingerprint. Fields 29–33 bind GRF1
publication sequence, device, inode, byte length and prefix CRC.
Fields 34–36 bind manifest generation, device and inode. Fields 37–40
bind the captured source registry cut device, inode, byte length and
prefix CRC. Fields 41–45 are stable FNV-1a hashes of the exact GRC1,
GQD1, GRF1, manifest and registry path strings, respectively; 46–47
must be zero. Hashes are mismatch detectors, not authentication.
An Unknown frame has only field 0 (plan ID) nonzero. Recovery requires
one Ready per plan and token, at most one following Unknown, ordered
CRC-valid frames and matching file identity. Any incomplete tail may be
a partially written Unknown, so GRO2 recovery leaves the file intact
and unavailable pending external reconciliation; it never truncates
back to a claimable Ready. A complete corrupt frame also fails closed.
Neither frame contains a native C++ object layout.

On restart the Outbox worker revalidates the exact GRC1 cut, preload
configuration, GQD1/GRF1/source evidence and a fresh owner replay
receipt before allowing a recovered Ready entry to be claimed. Replay
alone never grants send eligibility. In particular, a replay receipt
cannot create a new Ready record: only a fresh `VerifiedRiskOmsCutV1`
from a newly matched ACK and BusinessApplied transition may do that.
The replay receipt only identifies a previously committed GRC1 command
and may validate an already recovered, exactly matching GRO2 Ready.
Before claiming it, the owner and both workers must still be healthy;
a later journal fault fails closed. A fresh-cut claim probes the Journal
worker through the same `CommitGateV1`
that issued the cut. The cut carries a process-local gate instance identity,
so another healthy gate or worker cannot authorize it. The Outbox repeats
GRC1, candidate, reference and source validation after Unknown fsync and
before publishing the reserved Gateway slot; if it fails, Unknown remains
for reconciliation and no claim is published. The first single-partition simulated
chain does not reconcile incoming execution facts into the new volatile
Risk/OMS state. Its source validation therefore rejects any nonempty
ingress source until P0-4 adds the Execution/Position consumer and
reconciliation contract; it still verifies the complete registered
source set, identities and durable/classified watermarks. The Outbox
worker first reserves
an unpublished Gateway queue slot; if full, Ready remains unchanged
and it reports backpressure. With that slot held, it durably changes
Ready to HandoffUnknown, then publishes the reserved claim infallibly.
A failed or uncertain fsync releases the unpublished reservation,
produces no send and latches the Outbox unavailable until
recovery/reconciliation. HandoffUnknown is never automatically
retried, including after restart. The Gateway worker alone consumes the
simulated claim. Its response is `HandoffObserved`, not a venue ACK or
`VenueAcknowledged` authority. A bound queue consumer does not grant
claim admission; the running Gateway worker must activate it. Stop closes
admission before joining and drains published claims when possible.
The Outbox owns frozen decision and source journals; each preloaded
request evidence entry carries a copied candidate receipt and keeps its
issuing Gate and its Journal/Business state alive for verification.
Both worker queues are bounded; the owner receives asynchronous
completion events and never waits for either worker. P0-4 then covers
Execution/Position memory transitions. P0-5 covers process
kill, repeated restart, torn/corrupt frames and multi-source economic
reconciliation. P0-6 records latency, throughput, load and CPU/NUMA
conditions. Every PR requires exact-head Linux/macOS Debug/Release
CTest, independent review and post-merge main CI.

## Limits

One local WAL fsync is a local durability claim, not replicated or
physical-device zero RPO. This design does not authorize live trading,
cross-account Crossing, production Gateway, WAL deletion, secret or
permission changes, or bypass of existing Risk/OMS/Ingress authorities.
The GRC1/GRK1/OMJ1 coexistence and eventual migration must be
separately accepted before the new path can replace existing journals.
