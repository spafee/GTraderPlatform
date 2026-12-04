# Legacy Crossing Pair Quarantine V1

Status: offline durable inventory for historical GTB V1/V2 bindings whose
independent route provenance is unavailable. It does not migrate a binding,
create an economic fact, authorize OMS replay, or declare Risk/Position/
Settlement complete.

LegacyPairQuarantineV1 appends an LPQ1 record after validating the original
GTB framing and CRC. Each record binds the normalized original path, device,
inode, byte length and CRC-32 of the retained GTB file. Repeating the same
registration returns Replay; a changed identity at the same path returns
IdentityChanged. Reopening the inventory revalidates every original file.
Missing, renamed, replaced, modified, corrupt or truncated evidence makes the
inventory unavailable. Both LPQ1 and the original GTB WAL must remain intact.

The inventory is single-writer, append-only, CRC-framed and fsynced. It never
rewrites or removes a GTB file and does not convert V1/V2 into V3. Inventory
records mean NeedsReconciliation: historical economics remain isolated
until a later versioned migration contract proves source identity, exact OMS
first-result semantics, route provenance and all consumer cuts. The Risk
shared-source scan does not consume LPQ1 yet, so this component alone cannot
retire a legacy pair or unblock a V3-only directory.

This local filesystem contract does not prove cross-host fencing, independent
host behavior, production storage guarantees or real venue authority.

