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

- [ ] Verify exact-head platform, standalone and installed SDK checks across macOS/Linux Debug/Release. Retain the existing Linux owner trace controls.
- [ ] Keep the candidate as a Draft on top of the single-owner Host stack. Record owner layout, actual fault and shutdown outcomes and verification scope.
