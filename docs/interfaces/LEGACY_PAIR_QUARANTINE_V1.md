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
first-result semantics, route provenance and all consumer cuts. Risk can open
an explicitly configured existing inventory through a read-only shared-lock
reader. The reader validates framing, every retained GTB identity, the
inventory's opened/named file identity and its stable size, CRC, mtime and
ctime cut before and after scanning. It never creates or repairs an inventory.

GTB validation uses `PairOpenMode::InspectExistingReadOnly`: it opens the
existing pair with `O_RDONLY`, takes a nonblocking shared lock, verifies the
opened and named file identity, and does not sync, truncate, append, or repair
the pair. A complete V1/V2/V3 binding and optional checkpoint can be inspected.
A torn extra checkpoint tail is `CorruptJournal` and remains byte-for-byte
unchanged; only the explicit `RecoverExisting` writer/recovery mode may repair
that tail. Read-only instances may verify route checkpoints but every
`reconcile` overload returns `CheckpointIoError` without touching OMS or WALs.
Risk, LPQ validation and EMS checkpoint consumers use inspection mode. If a
writer currently owns the pair, the shared nonblocking lock fails closed.

A verified V1/V2 pair is returned as `NeedsReconciliation` with its exact LPQ1
entry and no pending fill or cancel work. Missing, malformed, duplicated,
replaced or changed evidence is `EvidenceUnavailable`. Both dispositions keep
the compatibility fill/cancel APIs unavailable, so Risk checkpoints and
Crossing/Position/Settlement publication remain blocked. A V3-only directory
continues through its existing route proof unchanged. LPQ1 alone still cannot
retire a legacy pair or unblock publication.

This local filesystem contract does not prove cross-host fencing, independent
host behavior, production storage guarantees or real venue authority.

