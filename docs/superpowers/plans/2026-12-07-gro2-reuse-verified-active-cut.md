# Reuse the Synced GRO2 Image When Retaining Its Cut

**Goal** Keep the retained-cut acknowledgement boundary and avoid reading the
same frozen history again while preparing an already-verified cut.

Verified recovery and append both sync the active descriptor and compare the
full frozen and active bytes immediately before the retained writer can build
a cut. Build the cut from that checked in-memory image under the same lease.
After the retention callback, recheck the complete files before returning
success. Explicit cut capture retains its separate sync and verification.

- [x] Exercise an archive mutation during cut retention and prove the
  simulated queue remains empty.
- [x] Share cut construction while preserving recovery, append and explicit
  capture ordering.
- [x] Measure the same local storage cases before and after the change and
  run the targeted offline regressions.
- [ ] Run SDK integration and hosted regressions on the candidate commit.
