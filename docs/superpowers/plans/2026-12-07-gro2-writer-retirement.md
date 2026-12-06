# GRO2 Writer Retirement Implementation Plan

**Goal** Retire the original GRO2 writer at an exactly verified split cut
and arbitrate successor admission across local process exits.

**Architecture** The original owner publishes a G2W1 retirement marker beside
its WAL while it holds the existing exclusive lock. The marker binds the
logical origin and the verified split evidence, including paths, file
identities, ordered archive catalog and continuation digest. Standard WAL
opens deny any entry at the reserved marker name, including a partial marker.
Successor admission checks a trusted receipt, verifies the full old history,
and holds the same original file lock.

**Scope** Local files, cooperating versions of the writer, and independently
retained receipts. Use a pre-existing durable parent and a controlled,
stable namespace. Preserve the original WAL file and bytes. Active
continuation append and Gateway Claim use separate acceptance. Product
routing continues to use the existing entry points.

## Implementation

- [x] Add fixtures for successful retirement, stale cut rejection, blocked
  standard reopen, exact successor proof and exclusive admission. Kill a
  process holding the successor lease and reopen using the same receipt.
- [x] Reserve the sibling `.g2w` name and check it before creating or opening
  the legacy WAL and after acquiring its lock. A present entry closes the
  legacy admission path. Resolve the entry relative to the opened parent.
  An overlong basename cannot receive the reserved suffix and retains its
  legacy admission behavior. An indeterminate namespace lookup fails closed.
  Include lookup allocations in the existing constructor failure boundary.
- [x] Publish the retirement marker after exact source and split comparison
  and source sync. Latch retirement immediately after exclusive creation.
  Sync the empty marker and its parent to commit the intent, then write and
  sync the payload. An initial sync failure leaves the durable outcome
  indeterminate and yields no receipt. Recheck both sources before returning
  a receipt. Reconstruct a complete marker receipt under the same lock from
  the trusted split snapshot. A partial marker remains closed to both writer
  paths.
- [x] Add a process-bound RAII lease. Acquire the old WAL's lock before
  validating the marker and exact split against its unchanged bytes. Hold
  that lock until the lease is destroyed. A short marker write or changed
  digest cannot confer a lease. Existing programs from before the new
  marker gate require rollout coordination before activation.
- [ ] Run product WAL, Claim, settlement and installed Host regressions, then
  verify the hosted Linux/macOS Debug/Release matrix.
