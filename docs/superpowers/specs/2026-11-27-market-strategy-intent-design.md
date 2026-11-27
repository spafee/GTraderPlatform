# Offline Market Data to Strategy Intent V1

## Purpose

Issue #5 still lacks a replayable Market Data → Strategy/ExecutionIntent edge.
The first slice gives a simulated strategy a deterministic, inspectable input
without granting it order, Risk, OMS or venue authority. It connects to the
existing `ExecutionIntentV1` and Risk/EMS simulation only after validation.

## Contract

- `NormalizedTopOfBookV1` is an in-process logical observation with tenant,
  venue, instrument, feed/partition/epoch, producer sequence, exchange and
  receive timestamps in nanoseconds, bid/ask ticks and displayed lots.
- A per-source sequencer accepts sequence 1 then contiguous successors. Exact
  duplicates return the first decision even when redelivered at a later
  evaluation time; a conflicting duplicate, old unknown
  sequence, gap, source identity change or regression of either exchange or
  receive timestamp is unavailable.
  Reopening requires deterministic replay from the beginning; no durable
  strategy checkpoint or producer ACK is claimed in this slice.
- An observation is usable only if bid and ask are positive, bid < ask, both
  quantities are positive, exchange time <= receive time, and receive time is
  no later than an explicit `evaluation_time_ns` passed to `evaluate`. The
  difference from evaluation time must be at most configured `max_age_ns`.
  Exact duplicate replay returns its first decision. Deterministic replay
  from the beginning must provide the original evaluation timestamp for each
  source sequence. No wall-clock read occurs inside the strategy. Missing
  master-data for lot
  and tick units remains unavailable; test fixtures supply integer units.
- A configured simulated strategy may produce at most one candidate for an
  accepted observation. Configuration fixes tenant, account, book, venue,
  instrument, side, positive threshold ticks, lots and a deterministic
  intent-id base. This V1 instance accepts exactly one fixed source identity
  and one immutable strategy configuration per tenant. The caller reserves a
  disjoint intent-id range for that source/config and must use a new range for
  another epoch/config. This is a caller provisioning precondition: the
  evaluator checks its own arithmetic bounds but cannot verify allocation
  against other processes or configurations. Reusing a range may cause an
  unrelated Risk command to appear as a replay; this V1 is not authorized for
  production or multiple uncoordinated strategy instances.
  Configuration includes `max_sequence` as the reserved interval upper bound:
  candidate IDs are `base + sequence` only for `1 <= sequence <= max_sequence`,
  with `base + max_sequence` checked for overflow at construction.
  A buy candidate requires ask <= threshold; a sell candidate requires bid >=
  threshold. The generated intent limit price is the configured threshold,
  never the observed quote. Otherwise the event is a valid no-signal. Generated intents set
  `risk_admission_token=0`; only Risk can issue that token.
- Deterministic intent IDs derive from the configured base and accepted source
  sequence with checked arithmetic. Duplicate replay returns the same result.
  The strategy must not directly create an OMS order or route plan.
  Only a valid observation, including a valid no-signal, consumes its source
  sequence. Gap, conflict, malformed, stale or range-overflow errors lock the
  in-process source unavailable. Recovery constructs a new evaluator and
  replays a trusted contiguous history from sequence 1 with the same explicit
  evaluation timestamps; this V1 does not repair a live stream in place.
  A caller of Risk/OMS/EMS supplies separate deterministic command, order and
  reservation IDs bound to that candidate; the strategy does not mint them.

## Acceptance

1. Replay valid, duplicate, gap, conflict, stale and malformed observations;
   fail closed with explicit reason and no partial intent.
2. Feed one accepted candidate (with risk token zero) to existing Risk
   admission, OMS reservation and EMS plan in an offline test. Only after
   Risk returns an admission may the caller attach its token for EMS. Fixed
   command/order/reservation IDs bind to the same candidate. A duplicate quote
   must not create another admission or economic fact.
3. Build and test local Debug/Release and Ubuntu/macOS CI at exact PR head,
   review, then integrate as a bounded simulated slice.

## Limits

This is not a real market-data adapter, price authority, clock-synchronization
service, durable feed consumer, live strategy, trading signal recommendation or
production order path. The existing OMS/Risk/Ingress/Fact authorities remain
unchanged. A later version needs an Instrument master and durable source
recovery before it can govern money or external orders.
