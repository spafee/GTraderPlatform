# Retired source history and successor manifest plan

**Goal:** Keep a previously published GTRT1 retirement cut verifiable after valid active-source, OMS and consumer-checkpoint appends, then publish an explicit active/retired-history successor manifest. The old WAL remains available to origin rebuild and late corrections.

**Current base:** GTRT1 is an immutable local exact-cut frame. Its bound identity is device, inode, byte size and frame CRC. `recover` currently requires the original complete readiness snapshot, so later legitimate appends make that exact recovery unavailable. GTM2/GTM3 still require every registered source.

## Historical verification

1. Decode the versioned GTRE1 evidence with strict lengths and unique source keys in original GTS1 registration order. Reopen GTRT1 with the full expected cut from a successor manifest. Fsync the file and parent, read it again, and reject a changed complete frame, path or identity.
2. Verify the predecessor manifest and its complete lineage as immutable files. Verify the saved GTS1 membership as a prefix of the current registry; enumerate every currently registered source separately so a later registration cannot be hidden.
3. Verify each saved file identity and byte/CRC prefix. The retired WAL, GTT1 and GTP1 must still match the terminal sequence exactly; active WALs and OMS/Risk/consumer journals may have valid appended suffixes. Reopen current WALs to check raw/classified watermarks never regress. A prefix match alone does not certify new business state.
4. Preserve the old GRC1 and GPC2 committed frames as evidence of the historical cut. Validate their saved byte prefixes and the files each checkpoint bound. A current complete cut after any append or late correction still requires new OMS, Risk and Position checkpoints; the old ones cannot certify the new state.

## Successor manifest

1. Add a separate GTM4 format that binds predecessor GTM3 identity, GTRT1 full cut, sorted `Active` and `RetiredHistory` entries, and every registered WAL identity. The retired entry includes terminal raw sequence and the retained WAL path. No physical deletion is performed.
2. Publish only after bound historical verification and a stable current GTS1/source cut. Recheck all memberships and watermarks immediately before and after file and directory fsync. An uncertain publication is recovered from the exact surviving file; no overwrite or blind republish.
3. A reader validates the complete lineage and returns `Active`, `RetirementPending`, `RetiredHistory` or `Unavailable` with an offending source and reason. Origin Position/Risk rebuilds still open retired WAL history; any optimization to skip it needs a separate durable materialized baseline.

The first GTM4 slice is an offline, read-only classification over the existing
GTM3 source set. It binds the complete predecessor, transition and registry
file cuts and every registered WAL identity. `Active` and `RetiredHistory`
require a current double-checked Risk and Position checkpoint; a valid append
ahead of either consumer reports `RetirementPending`. File or lineage damage
reports `Unavailable` with a reason and artifact path. A new registry member
invalidates this GTM4 until a later additive generation is published. Current
Risk/Position subscriptions still include the retained WAL; consumer APIs for
the active plus retained-history set and cross-restart quantity acceptance are
separate remaining work.

The first combined read API, `GTM4::rebuild_position`, holds the local
publication fence, verifies every manifest entry against the current Risk and
Position checkpoints, and rebuilds Position from all registered sources,
including retained history. It refuses a missing old source or an active
append before both checkpoints advance. A two-source simulation now verifies
that an old 4-lot fill reversed before retirement and a new-source 1-lot fill
still rebuild to 1 lot after GTM4 recovery. A correction arriving after
retirement is also simulated: the old 4-lot fill remains in retained history,
the successor-epoch reversal makes the prior current cut unavailable, both
consumer checkpoints advance, and restart rebuilds 1 lot. This remains a
local simulation;
this read API is not a materialized baseline or permission to omit old WALs.

`read_combined` returns one local read result containing Position lots, Risk
reserved lots for an explicit scope, the GTM4 cut, Risk journal/checkpoint
cuts, Position checkpoint cut and Position source snapshot token. The same
publication fence spans validation and both reads. It returns unavailable for
an unresolved correction or lagging checkpoint. This token is diagnostic
evidence for the local read, not a durable checkpoint, venue ACK, or permission
to skip retained WAL history.

The writer first syncs an unsealed frame, checks the exact captured readiness,
then appends the commit marker and syncs it. A changed cut before sealing
leaves an unreadable prepared file. The draft fence serializes cooperating
GTS1, WAL, OMS, Risk, checkpoint and correction writers across local processes.
It assumes that the private lock path is not replaced and that no raw writer
bypasses advisory locks. GTM4 classification remains inspection-only until
the combined active-plus-history consumer acceptance is implemented and
reviewed.

## Acceptance

- Two sources and both consumers: close the old simulated epoch, publish GTRT1, restart, publish GTM4, append an active event, advance both checkpoints, restart and recover the same quantities.
- New successor-epoch correction of an old execution invalidates the prior current cut until OMS and both consumers durably reconcile; old history is reopened and retained.
- Refuse missing/replaced/modified predecessor, GTRT1, WAL, OMS, GTC2/GTR2 or consumer checkpoint; unresolved gap, changed membership during publication, late old-epoch event and unbound transition recovery.
- Review exact HEAD, macOS local Debug/Release, Ubuntu/macOS CI Debug/Release, then post-merge main CI. All effects remain offline simulation.
