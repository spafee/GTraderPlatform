# Market Data to Strategy Event Loop Implementation Plan

> **For agentic workers:** Use the executing-plans workflow. Steps record the implementation and verification order.

**Goal:** Use the shared Event Loop to drive the existing durable Strategy decision workflow and migrate the quote entry of the existing GRC2 causal simulation.

**Architecture:** `StrategyQuoteEventLoopV1` owns the transport endpoints and the shared executor. One background thread owns the QD1 writer. Record evidence and route receipts stay in QD1.

**Tech Stack:** C++20, Runtime Event Loop and bounded SPSC, QD1, CMake, CTest.

**Spec:** `docs/superpowers/specs/2026-12-02-market-strategy-event-loop-design.md`.

## Constraints

- One source and Strategy configuration per adapter. Use preallocated queues and one outstanding worker request.
- Preserve QD1 formats, replay, validation and receipt behavior. Keep all filesystem operations outside the owner tick.
- Use single-host offline simulation.

## Task 1: Durable quote adapter

**Files:** Strategy adapter, QD1 verified prefix query, focused fixture and CMake registration.

- [x] Add a regression that creates a valid reference, submits a quote through the adapter, and requires the recorded candidate, exact replay with the original QD1 evaluation timestamp, and a recovered prefix.
- [x] Implement `start`, `bind_producer`, `bind_owner`, `try_submit`, `tick`, `try_take`, `stop`, and the recovered prefix and unresolved submission range queries. Expose recorded, replay and unresolved result types.
- [x] Prove input and output saturation without drops, a held worker with a queued head, exact replay vs gap and payload conflict, reference revocation and sync failure, and shutdown with unseen completions. Run the focused CTest.

## Task 2: Actual adoption and evidence

**Files:** `tests/grc2_causal_flow_v1_test.cpp`, `tests/strategy_quote_event_loop_v1_test.cpp`, `.github/workflows/cpp.yml`, and verification tooling when needed.

- [x] Replace the synchronous quote call in the existing causal simulation with the adapter. Join the writer and reopen QD1 for the same candidate receipt consumed by the downstream flow.
- [x] Compare direct and adapter decision records with the same quote/time workload, including byte stability on same-file reopening. Verify owner allocation and Linux syscall boundaries with positive and clean controls. Sample owner tick and worker decision wall time separately. PR #118's focused fixture sends the same Candidate, Replay and NoSignal quote/time sequence through the direct `DurableQuoteDecisionV1` path and the adapter; it verifies equal record lengths and byte-equal record payloads after the format headers, then reopens the adapter journal and requires byte-for-byte stability. The fixture records zero owner C++ allocations. Separate Debug/Release tick and worker timings are recorded, and the exact-head Ubuntu trace has injected-open and clean controls. See [PR #118](https://github.com/spafee/GTraderPlatform/pull/118) and [exact-head CI](https://github.com/spafee/GTraderPlatform/actions/runs/46912729736).
- [x] Run local macOS Debug/Release CTest, independent review, exact commit CI and postmerge main CI. Record adoption and verification in Issue #5. Exact head `c817d8b9f3796f0c4b443f09a31a2690c9f89384` passed 89/89 in both local configurations, with focused Strategy and GRC2 cases repeated 20 times and independent review completed. PR CI passed all four Ubuntu/macOS Debug/Release jobs; merge commit `c1898f6a8e8a4d1d1b7983c853328b9d51a5f279` passed all four main jobs. See [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/46912729736) and [post-merge main CI](https://github.com/spafee/GTraderPlatform/actions/runs/46916057489). The direct/adapter byte comparison excludes journal headers and compares decision record payloads; same-file reopen stability compares the complete adapter journal.

## Implementation record

- Verified the first fixture failed to build before introducing the adapter.
- The worker reads the recovered QD1 prefix with one verification of the stored bytes and historical authority. The returned snapshot stays immutable and is available after serialized startup.
- Independent read-only review identified two test gaps. Output backpressure now checks that a result has actually been published while the output slot is occupied. The sync-failure fixture recovers the same journal, checks the exact stored observation and timestamp, and submits its remaining quote.
- The concurrent producer fixture verifies distinct contiguous quotes through owner delivery and a reopened QD1 prefix.
