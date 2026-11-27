# Unified offline execution acceptance

Issue #5 asks for one business trace that crosses OMS, Ingress, Risk and
Position. `risk_correction_combined_acceptance_v1` now exercises the following
deterministic simulated trace on two registered sources:

1. Reserve 4 lots, apply a 2-lot partial fill, request and confirm cancellation
   of the remaining 2 lots.
2. Accept a 1-lot late fill on the successor source for the same reservation.
3. Durably commit and classify a successor-epoch Reverse of the original
   2-lot fill, then reconcile GTC2/GTR2, OMS and Risk.
4. Capture both Risk and Position consumer checkpoints. Restart all journals,
   verify both checkpoints and rebuild Position from both sources.
5. Replay the late fill and correction commands; neither changes the recovered
   quantities or invalidates the checkpoints.

At the final cut, OMS executed quantity and Position effective delta are both
1 lot. Risk reserved quantity for `(tenant=1, account=10, instrument=99)` is
6 lots, including a separate accepted 3-lot admission without an OMS order.
The test checks Risk reserved quantity is 1 lot before that admission, 4 lots
immediately after it, and 6 lots after the reversal. Thus, for this controlled
trace, the original 4-lot reservation has 3 lots of Risk liability plus 1 lot
executed by OMS after subtracting the unrelated 3-lot admission. This is a
test-specific reconciliation, not a per-reservation Risk query or a general
Risk/OMS balance law. The test also checks both raw sources are classified
through sequence 2. Before correction classification, Position checkpoint
capture must fail; Risk's pending-correction admission gate remains active.

Local macOS Debug and Release builds and full CTest each passed 36/36 on the
uncommitted branch. Exact-head CI and review are required before integration.
This verifies local simulated files and one Reverse, not a real gateway,
multi-level correction, cash, margin, settlement or production behavior.
