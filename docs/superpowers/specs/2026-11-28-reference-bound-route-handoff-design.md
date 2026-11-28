# Reference-bound simulated route handoff V1

## Requirement and boundary

Issue #5 has a durable GRF1 market reference cut, but a candidate can outlive
that cut before Risk and EMS admission. A GRO1 Ready record currently has no
reference identity. Add an opt-in route path that records the exact trusted
reference cut with a simulated Ready plan and refuses a claim after the cut
changes. Existing local simulation records retain their previous behavior.

This is an offline route gate. Risk admission and OMS reservation can happen
before a failed reference-bound enqueue and must be reconciled by their
existing owners. The check and GRO1 append are not atomic with a concurrent
GRF1 publication. The claim repeats the check at its own observation point;
there is no live venue send or cross-host publication fence.
If the second GRF1 check fails after route planning, Risk may already have
persisted its route binding. The failed enqueue leaves no Ready record, but
does not roll back that durable Risk state.
The supplied intent carries no reference cut, so the gate does not prove
which reference the strategy originally used. The path hash is a local
accidental-mismatch guard, not an authenticated identity.

## Format and behavior

- GRO1 type 3 is a reference-bound Ready frame. The six unused 64-bit fields
  store publication sequence, file device, inode, byte length, prefix CRC,
  and a stable hash of the reference path. The path itself is supplied as a
  trusted cut at enqueue and claim. The record cannot certify the contents
  independently without that cut and the GRF1 file.
- Enqueue requires `TrustedMarketReferenceCutV1`, validates its catalog scope
  against the intent, verifies currentness before route binding and again
  before appending. A stale or unavailable cut produces no Ready frame.
- A matching replay requires the same cut identity. A changed cut is a
  conflict for that plan ID. A bound Ready frame cannot be claimed through the
  old API; claim must supply the matching trusted cut and verify it is current
  before writing HandoffUnknown. A failure leaves Ready unchanged.
- Recovery retains the six fields and validates frame structure. The caller
  must supply a trusted cut after restart; recovery alone cannot mint one.

## Acceptance

Test a current bound enqueue and claim, stale cut before enqueue and before
claim, changed-cut replay, missing-cut claim, recovery of bound Ready, scope
mismatch, and legacy GRO1 compatibility. Run full local Debug/Release CTest,
exact-head four-matrix CI, review, merge, and post-merge CI separately.
