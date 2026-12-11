# Trading Application Host group implementation plan

> For agentic workers, use subagent-driven development for the SDK group and the application acceptance fixture. Run the relevant test before and after each change.

**Goal**

Coordinate multiple in-process Trading Application Host owners while preserving thread affinity, startup gating and reliable shutdown.

**Architecture**

Compose existing owner-local Hosts. The controller validates all registrations and releases startup in two phases; each owner runs and finalizes its own scheduler.

**Tech stack**

C++20 Runtime SDK, CMake, existing Strategy and causal Execution simulation fixtures.

**Spec**

[ADR-0024](../../architecture/ADR-0024-TRADING-APPLICATION-OWNER-GROUP.md)

## SDK group

- [x] Add a standalone regression for duplicate keys across threads, startup rollback, group release and shutdown after a late producer handoff.
- [x] Add the SDK header and source. Reuse the existing Host preparation, rollback and guarded scheduler. Export the header through the Runtime CMake package.
- [x] Run standalone Debug and Release on the same source and verify the public SDK installation.

## Platform acceptance

- [x] Register real causal Execution and Strategy on different group owners. The Execution projection must be constructed on its owner.
- [x] Exercise a live simulated fill despite a peer fault or pause, drain both owners and verify the Execution outcome and the Strategy journal.
- [x] Run the case through the platform and installed SDK selectors.

## Integration verification

- [x] Refresh the candidate onto `main` after the single-owner Host stack landed. Preserve the Execution-fault and Host Group coverage in the workflow filter.
- [ ] Complete the refreshed exact-head GitHub platform, standalone and installed SDK matrix across macOS/Linux Debug/Release. Retain the existing Linux owner trace controls.
- [x] Record owner layout, actual fault and shutdown outcomes and verification scope in the PR description and verification notes.

### Refreshed candidate evidence

For exact head `73aa2b99e2bcf67bac452b9cf0a7b3bcf5710078`, based on main `c97bddb9ac0c2f5c81237812483973ebf58bd568`, AppleClang Debug and Release builds of the GRC2 route-outbox, Host and Host Group targets succeeded. The seven focused Host, Host Group, cross-domain, early-producer, backpressure and execution-fault tests passed in both configurations. GitHub Ubuntu Debug/Release and macOS Debug passed. The macOS Release job has not completed: one push job was cancelled during build, while the PR job remains queued without a runner. Keep this item open until the refreshed hosted matrix completes.

### Earlier stacked candidate record

Exact head `66638b1bc7458cff9e4ec6b4d7e0edef575e5e86` passed PR #263 push and PR matrices on Ubuntu 24.04/macOS 15 Debug/Release (4/4 each), with platform CTest 202/202, standalone Runtime 26/26 and installed consumer 11/11. Nine trace-parser tests passed; both Ubuntu jobs exercised separate owner windows and detected injected `/dev/null` reads. PR #263 remained Draft on PR #260 at that time. See [PR #263](https://github.com/spafee/GTraderPlatform/pull/263), [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47660109660) and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47660172531).
