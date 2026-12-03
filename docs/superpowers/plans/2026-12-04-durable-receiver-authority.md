# Durable receiver authority: local offline slice

## Decision

Reuse the existing GFE1 append-only, fsynced fence log as the single local
authority for a receiver term and simulated effects. A receiver promotion must
compare a read-only GRP1 candidate file with the exact current effect append
order while holding the GFE1 log lock, then append the new term under that same
lock. An effect submission uses the receiver token issued by that log; stale
receivers and unavailable authority fail closed. A complete uncertain append
may replay after restart, while a torn tail is discarded before a new decision.

This model gives two independent processes a durable local decision point. It
does not replicate the authority, bind a separate external effect sink, or
provide cross-host consensus. Physical-host verification remains deferred.

## Steps

1. Add a red regression for stale candidate promotion racing with a new effect,
   process restart, competing receivers, torn or corrupt log, and stale receiver
   submission. Keep existing GFE1 tests unchanged.
2. Extend GFE1 state with effect append order and add atomic exact snapshot and
   compare-and-grant-with-prefix operations. Reuse its file identity, lock,
   checksum, fsync and recovery rules.
3. Add an internal offline receiver adapter that validates the writer token's
   scope and nonzero fields, then delegates receiver fencing and effect commit
   to GFE1. State clearly that writer authorization is supplied by a different
   authority in a real system.
4. Run local Debug/Release targeted and full tests, review the diff, submit a
   Draft PR, verify exact-head Linux/macOS Debug/Release CI, then merge and
   verify the exact main commit.
