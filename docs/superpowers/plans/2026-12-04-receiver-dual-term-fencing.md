# Durable Dual-Term Receiver Fencing Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Require durable current writer and receiver terms for every simulated receiver effect.

**Architecture:** Extend the existing GFE1 log with version 2 writer-grant and dual-effect frames. Keep the GRP1 receiver-prefix promotion under the same log lock. The internal receiver adapter grants writer tokens and submits through the dual-term path.

**Tech Stack:** C++20, POSIX `flock`/`fsync`, CMake/CTest.

**Spec:** `docs/superpowers/specs/2026-12-04-receiver-dual-term-fencing-design.md`

## Global Constraints

- Offline simulation only; no real trading, external effect, secrets or production deployment.
- Version 1 GFE1 frames remain readable and existing callers keep their behavior.
- Independent physical-host testing is deferred.

## Review Focus

- A stale writer retry of a previously applied operation must be fenced before dedupe.
- A valid receiver promotion must not reset the current writer term.
- A writer grant must not change receiver-prefix comparison or effect order.
- An uncertain frame surviving restart must replay once; a torn tail must not authorize a token.
- File replacement, corruption or unavailable authority must stop effects.

---

### Task 1: Versioned dual-term GFE1 frames

**Files:** Modify `runtime/internal/include/gtrader/runtime/simulated_epoch_fence_v1.hpp`, `runtime/src/simulated_epoch_fence_v1.cpp`; test `tests/simulated_epoch_fence_v1_test.cpp`.

**Interfaces:** `compare_and_grant_writer(expected_term,writer_id)` returns `SimulatedWriterGrantResultV1` containing distinct `SimulatedWriterFenceTokenV1`; `submit_dual(receiver_token,writer_token,operation_id,payload)` returns `SimulatedFenceSubmitV1`; `exact_snapshot()` adds current writer term/ID.

- [x] Add tests for writer grant, stale writer replay rejection, cross-term replay/conflict, restart, old v1 recovery, legacy-write rejection after grant, malformed version/kind and duplicate IDs across versions.
- [x] Run the targeted test and confirm it fails before implementation.
- [x] Add v2 grant/effect frames and state-machine validation under the existing GFE1 lock and sync rules; reject source-bound writer grants, overflow, and legacy effect writes after a writer grant.
- [x] Run targeted Debug/Release tests and commit.

### Task 2: Receiver adapter and fault matrix

**Files:** Modify `runtime/internal/include/gtrader/runtime/simulated_durable_receiver_authority_v1.hpp`, `tests/simulated_epoch_fence_v1_test.cpp`, `docs/architecture/ADR-0021-REMOTE-SIMULATED-RECEIVER-FENCING.md`.

**Interfaces:** `grant_writer(expected_term,writer_id)` returns a durable writer token; `submit(...)` delegates to `submit_dual` and no longer accepts arbitrary nonzero writer tokens. Expected writer term starts at 0; mismatch is distinct from unavailable at the core API.

- [x] Add adapter tests for interleaved receiver/writer promotions, child-process stale tokens, torn/corrupt log and sync failure.
- [x] Confirm tests fail before adapter change.
- [x] Implement adapter and document v1 recovery plus local-only authority boundary.
- [x] Run targeted and full local Debug/Release tests, review, commit, Draft PR and exact-head four-matrix CI.
- [x] Merge after gates and verify post-merge main four-matrix CI.

### Completion evidence (2026-12-09)

- PR #197 exact head `a219effe9de79587d5a8e63fcf630052de9b2cb8` added durable writer grants and dual-term effect frames to GFE1, retained V1 recovery, and adapted the simulated receiver authority. Its record notes the independent read-only review and fixes for important test gaps; GitHub has no formal review object.
- The PR's local macOS Debug/Release suites passed 137/137 each. Exact-head hosted CI passed Ubuntu 24.04/macOS 15 Debug/Release (4/4); its PR description's earlier “pending” note was stale, and the actual status checks are green.
- PR #197 is merged at `11b55b2d7d2c2513cafea86006b27f15bfea49bd`; post-merge main CI passed all four configurations: https://github.com/spafee/GTraderPlatform/actions/runs/47167351054.
- The current checkout contains the implementation and fault matrix; current full macOS Debug/Release CTest passed 213/213 each, including `simulated_epoch_fence_v1`.
- Boundary remains one local simulated authority/effect sink. This is not cross-host quorum, replicated prefix transfer, real external effect fencing, or production deployment; physical-host validation remains deferred.
