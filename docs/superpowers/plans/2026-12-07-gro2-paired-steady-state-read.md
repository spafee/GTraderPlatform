# GRO2 Paired Steady-State Read

Expose the Ready record and its current state from one complete WAL
verification. Use this read at GRC2 authority boundaries where the same
operation currently asks for status and record separately.

- [x] Cover Ready, Unknown, Missing, and corrupted history. Count the
  historical frames read by a single paired lookup.
- [x] Use the paired observation before and after Claim proof checks and
  for session-bound Unknown evidence. Keep independent validation across
  reservation, append, settlement capture, and publication.
- [ ] Run replay, wrong-session, rotation, and correction regressions,
  plus both local configurations and both hosted matrices.
- [ ] Compare the existing route-history workload on the base and
  candidate at multiple history lengths.
