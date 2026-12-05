# Independent route proof for historical Crossing pair migration

Issue #5 requires an additive migration for historical GTB V1/V2 and retains
the original WAL. LPQ1 supplies a retained-file identity and an explicit
reconciliation blocker. The historical binding and its OMS command describe
an economic outcome. Independent EMS route acceptance supplies the separate
authority needed to migrate that outcome.

## Verify the historical outcome

Use an explicit archived GIR1 decision and its originally recorded cut,
including device, inode, byte count and CRC. The migration caller must obtain
that cut from independently retained EMS evidence. The verifier compares the
retained GIR1 bytes to that cut. A freshly sampled cut from an unverified
file or a route reconstructed after the fact cannot substitute for the
archived evidence.

The existing GIR1 owner validates orders, holds and source registration before
writing a route acceptance. Its persisted source epochs and both classified
reports must agree. GTB V1 is a single-source legacy contract. Resolve its
epoch from the independent decision and require that both legs share the
same verified ingress stream. GTB V2 includes two explicit epochs. Compare all
fields encoded by the original GTB version and its exact retained checkpoint.
Reuse the V3 route, classified-report and OMS replay validation for both legacy
formats. Only an already recorded, matching pair fill passes. Absence,
incomplete processing, a prior different OMS result, or conflicting proof
keeps the pair in reconciliation. The verification path reads the original
GTB and OMS state without issuing a command, rewriting a frame or changing
the result of an earlier command ID. Validate the current OMS journal cut
before and after looking up command state so cached results cannot stand in
for changed durable bytes. An exact command whose first recorded result was
`Replay` retains its existing compatibility semantics if both original fill
records match. The Risk scan must enforce unique ownership of each source
event across GTB V3 and migrated dispositions.

The GIR1 recovery contract owns durable confirmation after an uncertain
write. The verification entry point consumes a confirmed route reader.
Preserve the independent decision cut and verify it again during outcome
verification. Reopening an unrelated, copied or replaced GIR1 pathname
cannot satisfy the supplied identity.

## Persist and consume an additive disposition

Use a separate versioned disposition journal with a stable key scoped to the
tenant and original GTB command. Bind the exact LPQ1 entry, the source GTB
identity, the independent GIR1 decision cut and the two classified event
identities. Revalidate before append, publish only after sync and retained-cut
validation, and replay the same disposition idempotently. A conflicting
disposition, an unconfirmable sync or source replacement keeps the economic
scan unavailable. Recovery verifies all references again before accepting
the persisted disposition. Keep the original GTB and LPQ1 files on disk.

LPM1 stores one immutable frame per tenant and original command under a
durably provisioned directory. The frame carries the exact quarantined GTB entry, the
normalized LPQ1 path and inventory inode, and the canonical archived route
binding. Appending other valid LPQ1 entries preserves the selected entry.
Publication syncs a private staged file, revalidates proof and staged bytes,
then creates the canonical name with a non-overwriting link and syncs the
directory. A staged file is provisional. The consumer enumerates canonical
record names and ignores only recognized staging filenames. If interruption leaves a canonical
name with uncertain directory sync, the storage worker confirms the retained
record and directory with fresh syncs before returning a recovered record.
The caller then verifies the record against the original sources. For the
same stable key, only a byte-identical valid record can return Replay.

The shared Risk scanner can exclude the two existing internal facts only
for a complete disposition and a fresh successful route and outcome check.
Ambiguous or unmatched dispositions keep the scan unavailable.
Position and Settlement continue to use the existing joined publication
boundary. The migration contributes no additional fact, OMS reservation,
fill or external send. An uncovered legacy source continues to block
publication while operators reconcile the original evidence.

## Verification sequence

Risk configuration opts into a dedicated LPM1 directory alongside the GTB
and GIR1 directories and LPQ1 inventory. A missing disposition reports
NeedsReconciliation. A corrupt, ambiguous, orphaned or unverified disposition
keeps evidence unavailable. Both fill and cancel discovery, and the joined
Position and Settlement publication path, must respect these results. The Risk
scanner verifies the migrated pair against the same source snapshot as its
V3 pair proofs and checks the inventory and all three directories again before
exposing results. The joined publication rechecks those cuts after the final
admission callbacks and requires the same cuts across checkpoint capture.
A byte-identical LPM1 already stored at the correct key can be revalidated
against its original GTB, LPQ1 and GIR1 identities. A replacement during a
publish attempt changes the observed directory cut and blocks that attempt.

1. Add read-only outcome verification and show it accepts both legacy formats
   with a real simulated EMS decision issued before the reports. Cover missing,
   mismatched and replaced route evidence, changed checkpoint bytes, missing
   legacy checkpoint, and repeat after reopening the original journals.
2. Persist the verified disposition and test interruption before and after
   sync, conflict, duplicate replay, and retained original paths and bytes.
3. Exercise migrated and quarantined pairs in the shared Risk scan and joint
   publication, including partial internal legs and external remaining
   quantity. Verify all consumer quantities and replay without additional
   facts, then run the four hosted configurations and post-merge main.

Archived historical evidence is an input to this offline migration. The
simulated acceptance fixtures exercise the verification capability.
