# Preallocated Risk/OMS simulation state V1

## Intent and authority

Issue #73 requires a pure-memory Risk/OMS transition in a simulated
partition before an asynchronous commit gate can authorize any external
send. This slice supplies bounded, owner-thread state machines using the
existing `contracts::ExecutionIntentV1`, `risk::AdmissionV1`,
`risk::QuantityRiskScopeV1`, `oms::Order`, `oms::View`, and
`oms::ReservationView` types. It does not make a second Order,
Execution, or Position domain schema. These new stores are the only
authorities in their isolated simulated partition; existing durable
GRK1/OMJ1 stores remain separate and are not silently combined with them.

The old `QuantityRiskLedgerV1` and `ReservationLedger` are process-local
and perform heap-backed map insertions. Wrapping them would not prove a
preallocated hot path. New fixed-capacity storage is therefore an
implementation of the same public business types and lot invariants,
not a parallel production authority. A later migration/replay slice
must explicitly establish compatibility with GRK1/OMJ1.

## Partition and storage

The composition class lives in `applications/trading_sim` so neither
Risk nor OMS depends on the other. It has separate Risk and OMS state
tables and exposes read-only Risk liability and OMS order views.
Construction allocates and value-initializes fixed vectors for Risk
limits and admissions, OMS orders and external holds, and command
receipts. It validates nonzero capacities in [1, 65536] before the
owner thread begins. A one-time `seal()` freezes configured limits and
orders and binds the sole owner thread; it rejects further preload.
Every transition and read method checks owner identity. Fixed linear
scans are chosen for deterministic bounded work and no container growth.
This first slice supports external holds only; internal Crossing requires
a separate two-sided partition/coordination design.

Risk limit keys are `(tenant, account, instrument)`. OMS order keys are
`(tenant, order)`, and reservation keys are `(tenant, reservation)`.
An intent must match the preloaded order's tenant, account, venue,
instrument and side; the intent lot amount may be a partial external
hold up to the order's available lots. Order revision and
reservation/command IDs must be nonzero. The Risk scope must have a
preloaded positive limit.
No limit increase or order replacement occurs after sealing.

## Deterministic transition

One combined command contains the canonical intent, Risk command ID,
OMS command ID, preloaded order ID/revision, and reservation ID. A
`prepare` result is a small, allocation-free value with status, slot
indices, next token, and the store generation. It does not change
economic state. Accepted commands require free admission, hold, and
receipt slots, enough Risk limit and OMS order capacity, and no existing
intent, command or reservation collision. An intent must also have
nonzero intent/account/book/venue/instrument/quantity, positive price,
a valid side and zero input Risk token, matching the current Risk
validation contract. Rejected commands with valid tenant and both
command IDs are recorded as first results where a receipt slot exists;
zero tenant or either zero command ID returns Invalid without receipt.
Both IDs are tenant-scoped keys for the **entire combined payload**.
An exact retry of both IDs and all fields returns the first result (or
Replay with the original admission and hold for a previous success).
If either ID already belongs to a different payload, including partial
reuse of one ID with another new ID, return IdempotencyConflict without
mutation. Lookup checks both IDs before business validation.
When receipt capacity is exhausted, return Backpressure without any
mutation or first-result claim.

`apply` accepts only a prepared value from the same owner and same
generation. A prepared business rejection writes just the first-result
receipt and increments the generation; a prepared success makes the
Risk reservation and OMS external hold in one noexcept, allocation-free
transition and writes the receipt. Replay, conflict, unreceipted Invalid,
and Backpressure do not consume a receipt or advance generation. A
stale preparation fails without mutation. A successful
result returns the existing `risk::AdmissionV1` token and
`oms::ReservationView`. The constructor accepts a nonzero first token
(default 1) so a replay cut can supply its next token; tokens never wrap
and exhaustion rejects. All
checked additions/subtractions preserve Risk reserved <= limit and OMS
external+internal+executed+cancelled <= original lots. A rejection
records its receipt only; it never reserves capacity.

When called from `InMemoryPartitionExecutorV1`, a business rejection
is a handled event: its callback `prepare` returns true and its
`commit` records the first result. Returning false is reserved for a
runtime failure that must latch the partition fault.

The state is volatile. `apply` is **not** a durable commit ACK and
confers no Gateway or EMS send authority. P0-3 must send the command to
an asynchronous Journal worker, wait for a durable ACK event, then
invoke this transition and a separate send gate. During the wait, the
relevant partition must serialize pending reservations or revalidate
and deterministically replay the committed command; if a preparation
has gone stale, ACK alone must never enable send. If the ACK is lost,
recovery/replay must resolve it before send. No production gateway is
connected in this slice.

## Evidence and limits

Tests run the state machine inside an `InMemoryPartitionExecutorV1`
owner callback, with construction/preload outside the hot-path scope.
They cover successful admission/hold, exact retry, changed-command
conflict, Risk and OMS capacity rejection, wrong scope/revision,
reservation collision, bounded receipt/admission/hold saturation,
stale preparation, wrong-thread use, and no allocation or guarded
storage calls during prepare/apply. They compare the shared lot
invariant against the existing OMS `View` shape. Debug/Release local
CTest, independent review, exact-head CI, merge, and post-merge CI are
reported as separate gates.

This does not yet prove locked memory residency, a complete application
hot path, direct syscall absence, durable ACK, GRK1/OMJ1 replay,
simulated Gateway ordering, cross-partition atomicity, production
readiness, or latency targets.
Issue #73 stays open.
