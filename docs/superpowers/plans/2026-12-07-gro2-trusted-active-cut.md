# GRO2 Trusted Active Cut

**Goal** Reject frame-aligned rollback and canonical frame substitution when
reopening a mutable continuation from a trusted committed cut.

Capture the physical active identity, the activation marker identity, the
original logical base, and the exact synced active prefix. A zero-byte cut has
a zero digest. Callers keep their latest cut independently and load it before
opening the continuation. Complete canonical records can extend a cut. Reads,
capture and verification stay off the owner hot path.

The cut covers the captured prefix. Durable custody and freshness of the cut
are caller requirements for a future Gateway Claim integration.

- [x] Test capture after process recovery, verified reopen, valid extension,
  same-inode aligned rollback, and replacement by a different canonical frame.
- [x] Capture under the existing lease and fsync gate. Verify the retained cut
  during explicit continuation recovery before returning a usable writer.
- [x] Run local WAL and installed SDK integration regressions.
- [ ] Run the hosted cross-platform checks on the candidate commit.
