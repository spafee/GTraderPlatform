# GRO2 Worker Rotation

The manifest-backed storage worker rotates a full continuation when it
needs room for a new Ready or Unknown. Entries preserve the logical WAL
identity and offsets across physical generations. Pending route proof
receipts remain with the existing outbox while its WAL is reopened.

- [x] Reproduce exhaustion on Ready and on Unknown in the simulated
  storage worker. Cover restart after sealing and after staging an empty
  successor.
- [x] Complete a physical handoff from the selected full cut. During
  startup, confirm the durable seal, accept only an empty verified
  successor and canonical empty cut store, and publish through G2M1.
- [x] Retry the original append after reopening the validated successor.
  Refresh the correction authority paths and recheck route authority
  before publishing a claim.
- [ ] Verify local Debug/Release, combined installed SDK, and both
  exact-head matrices.

After the seal, startup can complete a missing successor or adopt a
verified empty WAL and cut store. Incomplete or conflicting stage files
deny publication and remain available for diagnosis. A staged WAL binds
the same predecessor seal that the manifest commits. Route admission
then verifies the selected WAL and the complete historical chain.
