# Durable market reference cut for offline strategy V1

## Intent

Issue #5 asks for a coherent Instrument/Currency/Calendar/TradingDay/Book
contract. PR #54 supplies the logical value, but a strategy currently receives
an arbitrary process-local copy. A restarted simulator cannot establish which
reference revision it used, and an existing evaluator can continue producing
new candidates after its reference is superseded. This slice publishes one
local reference lineage with a durable, inspectable cut and makes that cut a
required input for the new durable strategy entry point.

## Authority and boundary

- One append-only GRF1 journal belongs to one fixed tenant, account, book,
  venue and instrument. Its first record establishes those IDs. A record has
  a strictly increasing publication sequence and carries the complete
  `MarketReferenceV1` value. Component IDs cannot change; component revisions
  may stay equal or rise, never regress. At least one revision must rise for
  a new publication. A component's content cannot change while its own
  revision stays equal. Repeating the identical publication request is a replay
  only if the caller supplies its exact publication sequence and payload.
- A complete GRF1 record has a version, bounded length, CRC, commit marker and
  the file device/inode observed by the publisher. Every record binds that
  same file identity. Copying identical bytes to another inode fails even on
  a cold open; this is a local accidental-replacement check, not an
  authenticated tamper proof.
  The writer holds an exclusive local lock, uses a no-follow regular-file open,
  checks its open descriptor against the named path before and after writing,
  fsyncs the file and parent directory, then reports publication. An
  uncertain write or fsync closes the writer and returns no published cut.
  A complete surviving frame remains inspection-only until explicit recovery
  takes the writer lock, verifies every frame and its embedded file identity,
  then performs a new file and parent fsync. Recovery with a trusted prior
  cut additionally proves continuity from that cut. The new sync point is
  not proof of the original ACK.
  Recovery of a torn, corrupt or missing journal returns unavailable; it never
  treats a torn first record as an empty catalog or truncates it. Identity
  continuity from a previously trusted cut is certified by anchored recovery.
  Unanchored inspection checks content and embedded identity but cannot
  create a trusted strategy or writer cut. Explicit `recover_trusted` may
  establish a new local sync point; reopening an existing journal for writing
  requires a trusted cut at its exact head.
- `MarketReferenceCutV1` is inspection data binding path, device/inode, byte
  length, prefix checksum, publication sequence and reference value.
  `TrustedMarketReferenceCutV1` is a distinct type issued only after
  successful publication or explicit synchronized recovery. A current read verifies
  the entire file at that cut, including path identity, and requires the cut
  to be the journal head. A later valid append makes an older current cut
  stale. An older prefix can be verified for historical inspection, including
  after a later append. GRF1 does not prove that a strategy decision was
  previously made or applied.
- `QuoteIntentEvaluatorV1` gains an explicit constructor from a verified
  current cut. Before evaluating each new quote, it rechecks the current cut.
  A changed, missing, replaced or corrupt catalog locks the evaluator and
  returns `Unavailable`; no candidate is produced by that evaluation. The
  check establishes currentness only at its observation point: a concurrent
  append afterward can make the returned candidate stale. Downstream Risk or
  route admission must check its own reference cut under a separate contract;
  this slice makes no atomic candidate-to-route claim. Exact duplicate quote
  replay may return its first in-process decision without revalidating
  currentness, but never mints another intent. The old value constructor
  remains an explicitly process-local simulator API for existing tests.

## Acceptance

1. Publish valid generation 1 and 2, cold restart through explicit sync
   recovery, and recover the exact head and
   prefix. Reject invalid reference values, ID changes, revision regression,
   duplicate sequence with changed payload, sequence gap and integer overflow.
2. Fault inject short write, fsync uncertainty and torn first/later frame;
   reject corruption, same-content inode replacement even on cold recovery,
   and in-place byte change. A failed second fsync
   leaves a surviving frame inspection-only until explicit anchored
   reconciliation syncs it. A successful append leaves an older historical
   prefix verifiable but makes its current cut stale.
3. A strategy using generation 1 emits a candidate, then generation 2
   publishes; the same evaluator rejects the next new quote and emits no
   intent. A new evaluator using generation 2 succeeds. Inspection after
   restart verifies the historical generation without claiming a prior
   strategy decision or enabling a route.
4. Run full local Debug/Release CTest, exact-head Ubuntu/macOS Debug/Release
   CI and review before merge; verify post-merge CI separately.

## Limits

GRF1 is a local simulator reference catalog, not a live instrument master,
exchange calendar, authenticated market feed, price authority, or settlement
valuation. No amount, FX, margin, PnL, venue ACK or real order is calculated.
The local lock and embedded inode are not cross-host fencing or protection
against an actor who can rewrite GRF1 and its checksum. Decision replay requires the
original quote, evaluation timestamp and a separately durable decision
record; GRF1 persists none of them.
