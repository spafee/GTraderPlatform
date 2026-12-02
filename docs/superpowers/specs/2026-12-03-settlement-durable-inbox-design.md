# Offline durable settlement inbox

Issue #5 calls for a downstream application acknowledgement that survives
duplicate delivery and restart. The input is the existing verified
`SettlementFactHandoffV1` view. The view's GPC2 cut identifies the observation,
and its scoped execution lines preserve the immutable original and any
reconciled correction.

## Ownership and receipt identity

Use one local append-only inbox per consumer ID and GPC2 file identity. Its
single writer owns the history of delivered cuts and the consumer's latest
applied execution view. Source Journal, Fact Ledger, OMS and Position retain
their existing authority. The inbox's application acknowledgement covers its
own durable execution view. The interface delivers lot and tick facts and their
revisions for offline reconciliation.

A delivery carries the existing verified in-process observation, with its
source token, complete GPC2 cut `(device, inode, offset, CRC)` and ordered
execution lines. Its validity as an as-of observation comes from the
`SettlementFactHandoffV1::read` factory. Replay uses the persisted observation.
Scope execution keys by tenant, venue, venue session and execution ID.
Encode every field of the original `TradeReportV1` and its event envelope,
the source epoch and the complete reconciled correction. The file identity
and offset in GPC2 establish delivery order. A repeated offset and exact
receipt payload returns the original receipt and preserves the latest
view. A repeated offset with different evidence or a conflicting payload
fails closed. A new offset must advance on the same GPC2 inode. Persist the
consumer ID, expected GPC2 identity and the inbox's own device and inode in
the file header. New creation uses exclusive creation. Recovery requires the
existing file and a complete header on the original inode.

Accept new executions and original-to-reconciled correction transitions. Keep
originals and existing corrections immutable. Refuse a view that loses an
earlier original, removes a correction, changes an effective trade without a
correction or forks an applied revision. Reconstruct effective lots from the
accepted input during validation and replay. Reverse preserves the original and
uses zero effective lots with an unavailable effective price.
Preserve Position's compatibility rule for one same-source correction at the
durable tail with OMS and GTR reconciliation, including when the source lacks
a separate classification frame. The whole difference between durable and
classified sequence must be that exact correction.

## Durability and recovery

Each receipt frame contains one complete applied view, encoded as explicit
little-endian versioned fields in a format local to the consumer. A frame has
a fixed header with independently checked magic, version and bounded length,
plus a payload checksum and commit marker. Acquire the repo's cooperative
local owner fence and exclusive file lock before recovery or append. Bind the
held descriptor to the named path, verify the old committed prefix and verify
the new frame after syncing. Publish the new view and acknowledge only after
the complete frame is durable. An uncertain write or sync faults the writer
and returns unavailable. On a fresh reopen, replay the complete valid frames
and revalidate their transitions. Recover a genuinely incomplete final frame
under the same locked descriptor. Accept an incomplete body for repair only
when its full header validates. A complete invalid header or frame, or a
replaced file, fails closed. Sync the recovered file after any tail repair and
before making replay receipts available. A complete frame can survive a
failed sync in cache, so this sync is required even without repair. Sync the
parent directory before admitting delivery, including after restart when the
creation entry may have survived only in cache.

Bound V1 by encoded frame and journal byte limits. A limit returns unavailable
without dropping history. Incremental delivery, file migration, transport to
a clearing venue and money values remain future interfaces.

## Acceptance

Cover first delivery, duplicate before and after reopen, new reconciled
correction, preservation of original lot and price, and recovery of the
latest consumer view. Cover conflicts at the same GPC2 cut, stale unseen cuts,
dropping or mutating earlier executions, and missing versus survived frames
after a failed sync. Inject same-path replacement and corruption on recovery.
Run local Debug and Release, four exact-head CI jobs, independent review and
the merged main matrix.
