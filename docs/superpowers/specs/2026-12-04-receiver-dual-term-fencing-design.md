# Durable dual-term receiver fencing design

## Intent

The current local receiver authority durably fences receiver IDs, but it
accepts any nonzero writer token in the same scope. A writer replaced in a
new writer term can therefore submit through the current receiver. This
offline slice makes both terms authoritative at the same simulated-effect
commit boundary. It advances the cross-host HA/Fencing goal without claiming
that one local file is a replicated or cross-host authority.

## Contract

- One GFE1 authority log owns a fixed scope, a monotonic receiver term and a
  monotonic writer term. Each term has one nonzero bound ID. A receiver
  promotion still requires an immutable GRP1 candidate with the exact
  ordered confirmed-effect prefix. A writer grant uses compare-and-grant on
  its own expected term. Both decisions are serialized by the same file lock
  and acknowledged only after a complete frame and file sync.
- A dual-fenced submission requires exact current receiver and writer tokens
  before operation-ID replay or conflict checks. Its durable effect frame
  records both IDs and both terms. A stale writer cannot replay even a prior
  successful operation; a current writer can replay an identical operation
  after either term changes. Different payload under one operation ID is a
  conflict. Uncertain writes return Unavailable and require same-ID retry
  after recovery.
- Extend the GFE1 frame format with explicit version 2 writer-grant and
  dual-effect kinds. Existing version 1 genesis, receiver grant, source
  binding and effect frames remain readable with their historical behavior.
  After any writer grant, legacy `submit` and `submit_durable` are fenced and
  a later version 1 effect frame makes recovery fail closed. A receiver
  authority recovering an older log without a durable writer grant cannot
  accept a dual-fenced effect until an explicit writer grant. Historical
  version 1 effects retain their original limited proof; upgrade does not
  retroactively authenticate them.
- Writer tokens have a distinct C++ type from receiver tokens. The writer
  term begins at zero; compare-and-grant with expected zero creates term one.
  A stale expected term returns TermMismatch; invalid ID, authority failure,
  overflow or a source-bound GFE1 file returns Unavailable. A v2 writer grant
  has nonzero ID, exactly next term and no source binding. A v2 effect must
  match both current terms/IDs, have a valid operation ID and payload, and
  must not duplicate any earlier v1 or v2 effect ID. Version/kind mismatches
  or complete malformed frames fail recovery closed.
- Missing/corrupt authority, path identity change, sync failure, invalid
  scope/ID, or term mismatch fails closed. No method silently creates a
  replacement log during recovery.

## Boundaries and alternatives

This is a local append-only authority and the sole simulated effect sink.
It does not establish remote replication, automatic leader election, a
separate external effect sink or production writer authentication. The
independent physical-host exercise remains deferred as requested.

Separate receiver and writer files were rejected: their grants and effect
commit cannot be checked atomically. A process-local writer token registry
was rejected because restart could restore stale authority. A real quorum
backend remains a later delivery; this slice fixes the dual-term protocol
that such a backend must enforce.

## Acceptance

Deterministic tests cover writer grant/restart, stale writer rejection before
dedupe, current writer exact replay and conflict, receiver promotion with
candidate prefix, stale receiver rejection, two independent processes,
legacy-write rejection after writer grant, complete-frame corruption, torn
tail, and full-frame sync uncertainty. Existing GFE1 version 1 tests remain
green. Local macOS Debug/Release and exact-head hosted
Linux/macOS Debug/Release CI must pass before merge; post-merge main CI must
pass. No independent physical host is used.
