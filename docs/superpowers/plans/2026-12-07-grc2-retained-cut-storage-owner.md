# GRC2 Partition Storage Recovery With a Retained Cut

**Goal** Let the standard offline partition storage worker recover a retired
GRO2 writer through the independently retained cut store.

Supply the retirement and cut-store receipts in the recovery configuration.
The storage worker owns and validates both leases before it can admit work.
Keep the legacy startup path, candidate evidence gates, hot-path boundaries
and asynchronous completion ordering. Reject a missing cut store on recovery.
Recheck the store and full frozen history at recovery activation, routed
completion, and correction handoff.

- [x] Run the normal owner recovery scenario with the original GRO2 sealed
  after a settled fill, then complete another fill through the active segment.
- [x] Configure and validate the retained writer on the storage worker, and
  maintain the original logical route identity for settlement evidence.
- [x] Revoke the cut store just before activation and remove a frozen segment
  while a correction is waiting for publication. Refuse both handoffs.
- [x] Verify the installed Runtime SDK and the accepted offline matrix. Exact
  head `a2f0ae1c9d67a169f93e123866948000bf4b394a` passed local serial
  Debug/Release CTest (196 each), the installed Runtime combination with
  Host PR #265 (11 selected tests), and push/PR Ubuntu 24.04 and macOS 15
  Debug/Release matrices (4/4 each). The matrix includes the platform suite,
  standalone Runtime, installed consumer, and GRC2 sampler cases. See
  [PR #277](https://github.com/spafee/GTraderPlatform/pull/277), [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47687219592)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47687224553).
  Real venue and deployment custody acceptance remain separate.
