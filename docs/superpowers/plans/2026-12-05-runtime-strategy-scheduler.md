# Strategy Runtime Scheduler Integration Plan

> **For agentic workers:** Use superpowers:executing-plans or superpowers:subagent-driven-development. Check off each acceptance step after verification.

**Goal:** Run the durable Strategy quote owner through the same installed Runtime scheduler as the causal Execution owner.

**Architecture:** Start the QD1 worker and bind the owner before registering the Strategy event loop. The producer binds independently through its existing entry point. Keep command delivery, durable decision writing, completion handling and shutdown in the existing Strategy adapter. Exercise a hot and a cold Strategy partition with separate journals.

**Spec:** [Single-owner Runtime partition scheduler](../specs/2026-12-05-runtime-partition-scheduler-design.md)

## Acceptance

- [x] Add a failing regression in `tests/strategy_quote_event_loop_v1_test.cpp` for owner and scheduler registration.
- [x] Hold the first hot partition QD1 sync with a deterministic latch. Verify that cold Strategy completes its candidate while the hot partition is backpressured, and verify the hot partition drains in order after release.
- [x] Add `register_with` to `applications/strategy_sim/include/gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp` and implement it in the corresponding source file. Publish Strategy fault state from its callbacks so both scheduled and direct delivery reject submissions after failure.
- [x] Check existing direct ticking and restart, scheduled replay, owner-only registration, fault isolation, graceful stopping with pending Strategy completions, and forced stop with unresolved work.
- [x] Run Debug/Release CTest and the installed SDK consumer.
- [x] Verify the hosted Linux scheduled-owner syscall trace and injected owner-I/O control. Exact head `59e922de4fe3bfe542bc8059fd4d11466a8cfbac` passed PR CI; both Ubuntu Debug/Release jobs passed the scheduled Strategy owner-command/completion trace and detected the injected forbidden read. The subsequent main merge commit `409719555d8833047a76c3962360d87f69dea3fc` passed Ubuntu/macOS Debug/Release (4/4). See [PR #250](https://github.com/spafee/GTraderPlatform/pull/250), [exact-head PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47522963468) and [post-merge main CI](https://github.com/spafee/GTraderPlatform/actions/runs/47531304643).
