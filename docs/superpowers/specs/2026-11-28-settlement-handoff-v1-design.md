# Offline settlement fact handoff V1

## Intent

Issue #5 asks for a settlement interface bounded by immutable execution facts,
corrections and reconciliation. The platform currently has a complete local
Position lot snapshot and durable consumer checkpoint, but no read-only
per-execution handoff for a later clearing adapter. A consumer needs the
original trade, its effective lot/price revision, and the exact local source
cut that made the record complete. It must never infer cash, margin, PnL,
cleared opening balance or exchange acceptance from this handoff.

## Authority

- GTW ingress owns raw order and classification. The immutable original
  `TradeReportV1` is the only trade origin. GTC2 owns a correction fact; GTR2
  plus OMJ prove that the correction was reconciled. A correction is emitted
  as an explicit revision of its original execution, never as a replacement
  of the original or an unrelated new fill.
- GTM3/GTS1 define the complete current source set. GPC2 and
  `PositionDeltaProjectionV2::rebuild_opened` prove a local complete lot cut
  over all those sources. The handoff accepts only already-opened journals and
  correction pairs matching the manifest and the GPC2 evidence. Any stale
  checkpoint, raw/classified gap, missing/replaced file, unresolved correction
  or manifest membership change makes the whole handoff unavailable.
- The handoff is a read-only in-process value. It has no disk or wire schema,
  no venue ACK, no settlement instruction and no external delivery guarantee.
  A later adapter must define its own durable inbox and application ACK.

## Output

`SettlementFactHandoffV1` contains a pinned `PositionSnapshotTokenV2`, the
validated GPC2 file cut, and one line per original execution. Each line keeps
the original trade's identity, source event, account, instrument, side,
original lots and price ticks. If a reconciled correction exists, the line
also carries its CorrectionId, source key, revision, kind and replacement
lot/price fields; a Reverse sets effective lots to zero and effective price
to unavailable while retaining the immutable original price. Lines are sorted by
`(tenant, venue, venue session, execution)` and duplicate keys reject the
entire handoff. No currency or amount is calculated.

## Read algorithm

1. Under the local retirement publication fence, verify the current GPC2
   against the exact manifest, registry, OMS, sources and correction pairs.
   Build the existing complete Position V2 projection and retain its token.
2. Enumerate all immutable originals in registered sources. Associate each
   correction only with the exact target and original source key already
   validated by the complete Position projection. A missing target, fork,
   duplicate source/CorrectionId or unsupported revision fails closed.
3. Sum signed effective lots by `(tenant, account, instrument)` with checked
   arithmetic and compare with Position V2's complete lot snapshot. Reverify
   GPC2, manifest membership, OMS position and all source/correction cuts
   before returning. The output contains no partial lines on failure.

## Acceptance

- A two-source scenario emits the original partial fill, late fill and
  corrected original as distinct identified lines, with the corrected
  effective lots and the same aggregate lot total as Position V2.
- Reopen all files after a simulated process restart and produce the same
  semantic lines and a newly verified local cut. Replaying the same correction
  does not duplicate a line.
- Pending raw correction, OMS-only or GTR2-only reconciliation, stale GPC2,
  missing/replaced source or correction file, wrong correction target and a
  newly registered source all return unavailable.
- Run local Debug/Release full CTest, exact-head Linux/macOS Debug/Release CI,
  independent review, merge under existing authorization and post-merge CI.

## Limits

V1 supports the existing single-revision correction contract. It does not
assert external clearing completeness, trading-day or instrument master data
authority, money precision, cost basis, margin, PnL or production readiness.
