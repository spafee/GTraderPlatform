# ADR-0015: Additive local source generation transition

Status: Proposed offline contract. Retirement and upstream venue authority remain open.

## Requirement

GTM2 currently persists one immutable required-source set. GTS1 can append a new `(tenant, producer, partition, epoch)` WAL, but that makes the old GTM2 no longer match the registry. Publishing an unrelated new GTM2 with an arbitrary generation would not prove that the old source history was retained. A first local generation transition must add a registered source without dropping or rebinding an earlier one.

## Decision

Keep the GTM2 byte format and immutable manifest files. `publish()` creates only generation 1. `publish_next()` requires an already validated predecessor, a distinct new path, the next generation number, and a current GTS1 set that strictly contains every predecessor stream with the same registered WAL device/inode. The new required list must equal the current registry set, so omission and duplicate streams fail before file creation. Every newly added stream is a new `(tenant, producer, partition, epoch)` identity; a new epoch for an existing producer/partition must exceed the predecessor maximum and any earlier new registration in GTS1 append order. Earlier WALs remain required and readable. This is an additive transition, not retirement or physical replacement of an old WAL.

`recover()` can parse a later GTM2 but does not mark its lineage validated. `recover_next(path, predecessor, registry)` checks consecutive generation, strict predecessor subset, stable file identities, current WAL path identities, and the predecessor manifest's own pathname before making a later generation usable. The returned object retains the predecessor manifest pathname and file identity for later `matches()` checks. After restart the caller must reconstruct the chain in order; a missing or replaced predecessor makes the later generation unavailable. A complete new GTM2 whose publication acknowledgment was lost can be reconciled by this recovery procedure.

This process-local lineage verification does not cryptographically bind GTM2 bytes to a predecessor or establish who authorized the required stream inventory. It does not permit retirement: that requires a terminal raw sequence, correction/OMS and consumer barriers, and a separate durable transition record. Neither an additive generation nor its local snapshot is a cross-source atomic cut or cross-host fence.

## Verification

Publish generation 1, register a new epoch WAL, publish generation 2, restart, recover both manifests in order, and rebuild a projection that includes both streams. Reject skipped generation, omitted predecessor, unchanged membership, stale predecessor path, missing/replaced WAL, a non-increasing epoch, and two new same-scope epochs registered in descending order. Direct recovery of a later generation must remain unusable until lineage validation. Run macOS Debug/Release full CTest and exact-head Linux/macOS CI.
