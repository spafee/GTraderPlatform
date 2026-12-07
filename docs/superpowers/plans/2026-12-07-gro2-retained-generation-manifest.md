# GRO2 Retained Generation Manifest

**Goal** Recover the current continuation from a durable manifest receipt and
the original retirement receipt.

- [x] Exercise competing admission, restart after publication, and a torn final
  manifest record.
- [x] Bind each manifest record to the original retirement, its preceding
  record, the previous seal, and the new generation's initial cut store.
- [x] Select the active generation through ordinary worker recovery, including
  route evidence and activation checks.
- [ ] Verify the focused tests, complete suites, and hosted matrix.


The manifest is a sequence of fixed-size G2M1 records. Retain the manifest
receipt and the original retirement receipt outside the journal. Each record
binds the previous record digest, its generation number, the successor's
initial cut-store identity, and the predecessor's seal. The worker holds
the manifest lease while active and verifies the current active cut and the
complete GRO2 history before enabling route evidence.

Prepare the empty successor and its cut store after sealing a full segment.
Close those handles before calling `advance`. If the process dies after the
manifest commit, reopening selects the new generation. If it dies between
sealing and the commit, the old writer stays retired. Recover the seal and
retry publication with the independently retained successor store receipt.
A short manifest record denies selection until its custody is resolved.
Runtime rotation and real venue validation are separate acceptance steps.
