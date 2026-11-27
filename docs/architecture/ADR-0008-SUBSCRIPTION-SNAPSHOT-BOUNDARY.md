# ADR-0008: Registered source snapshot and consumer checkpoint boundary

Status: Proposed; offline simulation only. No implementation or global consumer ACK is claimed by this ADR.

## Problem and authority

The source registry currently records a set of stream-to-WAL path identities. A healthy registry and individually healthy journals do not prove that the set covers every required producer partition, nor that their independently read watermarks form one atomic snapshot. The V1 position projection exposes observed per-source cursors; the V2 correction projection handles one stream and one correction. Neither cursor is a durable subscription ACK. Presenting their output as a complete cross-stream position would hide a missing source or a correction awaiting OMS reconciliation.

The ingress journal owns raw producer order and durable receipt. The source registry owns local source membership and file identity. The fact ledger owns validated economic facts. OMS owns order fills and reservations. A consumer owns its checkpoint. No consumer may infer completeness from its own arithmetic or from the fact count.

## Proposed contracts

`SourceManifestV1` names a tenant, a generation, and the exact required `(producer, partition, epoch)` streams. It is durably published before the first event of that generation may be acknowledged to an upstream adapter. A source absent from the manifest is not silently discovered into a complete snapshot. Add and retire are explicit generation transitions; retirement requires a documented terminal raw sequence and a consumer barrier. A new epoch is a distinct stream even when a producer and partition are reused.

`SourceLifecycleV1` has `RegisteredUnconfirmed`, `Healthy`, `Quarantined`, `Missing`, and `Retired` states. A registration fsync uncertainty or a WAL whose descriptor/path identity differs from the registry remains unconfirmed or quarantined. Repair must reopen and validate the registered identity and replay before it can become healthy. Retiring a source does not erase its history needed by a checkpoint.

`SnapshotTokenV1` contains the manifest generation, a deterministic sorted list of every required stream, each source's registered file identity, raw durable and classified sequence, economic fact version, and correction reconciliation checkpoint. It also contains the OMS journal generation/position used for the same read. The token is an immutable description of a validated cut, not merely a timestamp or a hash of a best-effort scan. Its serialized form must be versioned with length and checksum; C++ object layout is not a wire format.

`CompletenessV1` is `Complete` only when the manifest is present, every required source is healthy and identity matched, its raw stream has no unresolved gap or unclassified event at or before the selected cut, all economic chains through that cut validate, and every correction affecting the read has a durable OMS reconciliation marker. Otherwise the result is `Unavailable` with explicit source/reason diagnostics. A later raw event cannot be omitted from a supposedly current complete result merely because an earlier token was valid; callers must request an explicit as-of token if they want an older cut.

`ConsumerCheckpointV1` binds a consumer ID and schema version to a `SnapshotTokenV1`, the last applied economic fact/correction identity per source, and the deterministic projection version. Its store uses an atomic durable replace or append protocol with recovery of the previous complete checkpoint after a torn write. Advancing the checkpoint is a separate operation after the consumer's state is durable. `DurableCommitted` at ingress and a local GTR2 consumed marker do not advance a global consumer ACK. On restart, replay from the checkpoint is idempotent; a changed manifest generation requires reconciliation rather than cursor reuse.

## Consistent read protocol

For the first local implementation, take a registry membership lock, open and retain all expected WAL descriptors, and validate their registered file identities. Capture each source's generation and watermarks, the correction checkpoints and OMS position. Build the projection from that fixed set, then re-read the manifest generation, source watermarks and identities, and OMS position before returning. If any marker changed, retry a bounded number of times; after that return unavailable. This optimistic retry protocol establishes a stable observed cut only when all components expose monotonic versions for every relevant mutation. Until those versions exist, the API must return unavailable for concurrent writes rather than assert atomicity. Cross-process writers require the same version/lock protocol; a single-process mutex is insufficient.

The consumer then durably stores its projection and checkpoint, revalidates the token, and only afterwards may advance an upstream ACK according to the adapter's verified replay contract. A failed checkpoint write or unknown fsync outcome requires recovery and comparison of the persisted token before any ACK. The adapter must stop or backpressure if it cannot replay from the last confirmed raw sequence. This ADR does not assert that an external venue supports such replay.

## Required tests and adoption gate

Use at least two registered streams and two consumers (OMS reconciliation and position) on the same manifest generation. Inject missing, replaced, locked and quarantined WALs; registration fsync uncertainty; an unresolved gap; a pending correction; source add/retire; simultaneous append during snapshot; checkpoint torn write and fsync uncertainty; crash between projection persistence, checkpoint persistence and ACK; repeated restart. A result may be marked complete only when every required source and consumer marker is reconciled and exact-head Linux/macOS Debug/Release CI runs the tests. Existing single-stream V2 rebuild and V1 source cursors remain limited to their documented scope until that gate passes.

Alternatives rejected for this stage: summing independently captured source cursors as an atomic snapshot, equating registry health with manifest completeness, using OMS/GTR2 progress as the raw producer ACK, and storing one global integer offset for multiple partitions. Each loses either source coverage, a consistent cut, or replay safety.
