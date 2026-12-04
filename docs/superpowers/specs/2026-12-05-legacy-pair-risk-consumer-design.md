# Legacy Pair Risk Consumer Design

## Intent

Make the shared Risk recovery scan explicitly consume the durable LPQ1 quarantine inventory for historical Crossing GTB V1/V2 pairs. A verified inventory entry must be reported as `NeedsReconciliation`, while the Risk scan remains blocked from returning any pending economic work. This replaces an indistinguishable generic scan failure with an auditable, identity-bound blocker; it does not release the legacy pair into the economic path.

## Current evidence

`LegacyPairQuarantineV1` records the normalized original path, device, inode, size and CRC, and verifies the retained source on recovery. `DurableQuantityRiskLedgerV1::discover_unreconciled` calls `verified_internal_pair_facts`; that scan accepts only checkpointed GTB V3 pairs with route proof and currently returns unavailable for a legacy pair. The inventory is not consumed by Risk.

ADR-0022 requires original V1/V2 WAL retention and says LPQ1 alone cannot migrate a pair, apply OMS, establish route provenance or unblock Risk/Position/Settlement publication. A future versioned disposition proof is required before a quarantined source can leave the fail-closed state.

## Goals

- Add a non-mutating, read-only way for the Risk scan to open and validate an existing LPQ1 inventory. It must not create a missing inventory or contend as a writer by taking an exclusive lock.
- Match each legacy pair discovered in the configured pair directory to exactly one LPQ1 entry by normalized path, device, inode, byte size and CRC. Revalidate inventory and directory identities across the scan.
- Add one structured Risk source discovery outcome shared by fill and cancel discovery. It distinguishes `Ready`, `NeedsReconciliation`, and `EvidenceUnavailable`; `Ready` carries the existing pending fill and cancel vectors, while `NeedsReconciliation` carries only verified legacy blockers and contains no pending economic work.
- Preserve the current optional fill/cancel APIs as compatibility wrappers: return pending results only for `Ready`; return no value for either blocker or unavailable evidence. Existing ExternalFill/ExternalCancel reconciliation, Risk consumer checkpoint, Crossing recovery handoff, and route-planner gates must therefore remain blocked on either non-ready status.
- Keep V3 pair verification and its internal fact mapping unchanged when no quarantined legacy pair blocks the scan.
- Fail closed if a legacy pair has no inventory entry, an LPQ entry is missing/corrupt/duplicated, any source identity changes, or the scan observes an unrecognized pair-directory entry.

## Non-goals and anti-goals

- Do not infer route provenance from V1/V2 bindings, rename/copy them into V3, replay OMS, create Risk/OMS/Position/Settlement facts, or retire/delete the original WAL.
- Do not treat a `NeedsReconciliation` result as `Ready`, as a successful consumer checkpoint, or as permission to publish any economic cut.
- Do not implement the future proof-backed migration/retirement transition in this slice.
- Do not change venue behavior, production configuration, Secrets, permissions, or live trading.
- Independent physical macOS/Linux host validation remains deferred by operator instruction.

## Design choices

1. Keep LPQ mutation and observation separate. The Risk path uses a read-only view that opens an existing regular file without `O_CREAT`, takes a shared nonblocking lock, verifies opened and named identity, CRC framing and referenced GTB identities, and exposes an immutable entry snapshot. The writer retains exclusive locking and append behavior. The reader also binds file size, whole-file CRC, nanosecond mtime/ctime, and path identity before and after a scan; it rejects symlinks and detects path replacement or mutation. A shared lock blocks cooperating appenders while held.
2. Add one structured combined result alongside the legacy fill/cancel APIs. `Ready` carries both existing pending vectors. `NeedsReconciliation` carries only exact verified legacy inventory entries. `EvidenceUnavailable` carries no economic data. Existing APIs remain conservative wrappers.
3. During internal-pair scanning, a V1/V2 pair is not converted into an internal fact. It is accepted only as a verified inventory blocker. If any blocker exists, the overall discovery result is `NeedsReconciliation`, with no pending economic work returned, even if unrelated active sources contain reports.
4. Validate that every legacy file in the configured pair directory has one matching inventory entry, and that every inventory entry scoped to that directory still names the same file. Recheck directory, LPQ and source identities before returning either `Ready` or `NeedsReconciliation`.
5. V3 route-backed pairs continue through the existing OMS, route, source registry, and Ingress proof path. LPQ does not alter that path. Existing reconciliation/checkpoint/handoff/planner entry points continue to fail closed through the optional API wrappers.

## Acceptance

- Valid quarantined V1 and V2 files yield `NeedsReconciliation`, include their exact path and identity, and return zero pending fills/cancels; no OMS/Risk/Position/Settlement state or source bytes change.
- An unregistered legacy file, missing LPQ, malformed/CRC-invalid inventory, duplicate/conflicting record, changed inode, changed bytes, renamed path, directory replacement, or inventory replacement yields `EvidenceUnavailable` and no economic result.
- A V3-only directory with valid route proof and no LPQ blockers preserves the existing `Ready` results.
- Concurrent LPQ writer causes the read-only consumer to fail closed without waiting or modifying files.
- Compatibility APIs still return pending work only on `Ready` and return `nullopt` on either non-ready outcome.
- Targeted Debug/Release tests and full local CTest pass; hosted Ubuntu 24.04/macOS 15 Debug/Release CI passes for the exact commit. No independent physical-host or production claims.

## Implementation discretion

The builder may choose whether the read-only snapshot is a sibling reader class or a dedicated open mode, and how to name the structured outcome, provided the above behavior and compatibility contract are met. The inventory path must be explicit in the Risk configuration; it must never be guessed from the pair directory.
