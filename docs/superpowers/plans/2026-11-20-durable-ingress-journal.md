# Durable Execution Ingress Journal Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add a single-stream, append-only durable ingress journal that fsyncs accepted trade reports and deterministically replays committed records into the existing fact ledger after restart.

**Architecture:** Add a POSIX-backed journal component with an explicit V1 byte encoding, length/version/checksum/commit marker, strict contiguous sequence checks, fail-closed I/O/corruption handling, and replay into the current in-memory `ExecutionFactLedger`. A torn final frame is recognized as an uncommitted tail, truncated to the last committed frame, and synced; a complete frame with invalid checksum or content disables the journal.

**Tech Stack:** C++20, CMake, CTest, POSIX file APIs (`open`, `write`, `pread`, `ftruncate`, `fsync`).

**Spec:** GitHub Issue #4, section “2026-11-19 自主架构决策：P0 默认工程方案”; repository ADR-0003 and `docs/interfaces/CONTRACTS.md`.

## Global Constraints

- Simulation and offline verification only; no live venue routing, real orders, production deployment, secrets or permission changes.
- `DurableCommitted` is returned only after the complete frame and commit marker have been written and `fsync` succeeds.
- The journal owns its persisted raw stream sequence; the fact ledger remains the economic fact owner.
- A gap, conflicting payload, corrupt committed frame, or I/O failure must not silently advance the stream.
- The V1 file format is independent of the in-memory C++ object layout and rejects unknown versions.
- The current slice supports one configured `(tenant, producer, partition, epoch)` stream and normalized trade reports only.

## Review Focus

- Crash leaves a partial final frame: reopen must truncate only that tail and retain earlier committed reports.
- Complete frame checksum or commit marker is wrong: reopen must fail closed without replaying that frame.
- Duplicate report after restart: replay must not add a second economic fact.
- Sequence gap or stale sequence: append must leave both the file and durable high-water mark unchanged.
- An unavailable journal path: append must not receive `DurableCommitted`, and the instance must refuse input while unhealthy.

---

### Task 1: Durable single-stream journal and restart replay

**Files:**
- Create: `applications/execution_ingress/include/gtrader/execution/ingress_journal.hpp`
- Create: `applications/execution_ingress/src/ingress_journal.cpp`
- Modify: `CMakeLists.txt`
- Create: `tests/execution_ingress_journal_test.cpp`
- Create: `docs/architecture/ADR-0004-DURABLE-EXECUTION-INGRESS.md`
- Create: `docs/interfaces/EXECUTION_INGRESS_JOURNAL_V1.md`
- Modify: `docs/interfaces/CONTRACTS.md`

**Interfaces:**
- `ExecutionIngressJournal(path, stream)` opens and recovers the journal and replays committed trade reports into its owned `ExecutionFactLedger`.
- `commit_durable(report)` returns the durable boundary; `apply_committed()` applies pending input; `append(report)` composes both for the simulator.
- `last_durable_sequence()`, `ledger()`, `healthy()`, and `recovery_status()` expose read-only state needed by simulation and tests.

- [x] **Step 1: Write failing tests** for durable append and restart replay, exact duplicate, sequence gap without mutation, torn-tail truncation, complete checksum corruption fail-closed, and unknown format version rejection.
- [x] **Step 2: Run the focused test and verify the expected missing-component compile failure.**
- [x] **Step 3: Implement fixed-width big-endian V1 encoding, length/version/checksum/commit marker, complete-write plus `fsync`, one-stream epoch checks, and replay. Keep the POSIX descriptor poisoned after uncertain I/O until reopen.
- [x] **Step 4: Run focused tests and confirm all journal scenarios pass.**
- [x] **Step 5: Update ADR and interface documentation** with the concrete durable boundary, torn-tail versus committed-corruption policy, supported scope, and explicit remaining gaps.
- [x] **Step 6: Run complete CMake build and CTest in Debug and Release; run `git diff --check`.**
- [x] **Step 7: Review the branch diff and record the exact command results before commit.**

**Verification record:** AppleClang 17; Debug configure/build/CTest 4/4 passed; Release configure/build/CTest 4/4 passed; focused Journal CTest passed; `git diff --check` passed. The first focused run caught an incorrect frame-size constant, and a later contract test caught acknowledgments being reported as applied on rejected retries; both were fixed with RED→GREEN cycles. No actual disk-full/fsync fault was injected.

**Acceptance boundary:** This is one verified durable single-stream trade-report slice. It does not complete Issue #4: source resynchronization, persisted quarantine for non-economic or business-rejected records, disk-full fault injection, venue-specific identity scope, multi-stream operation, or production use remain unimplemented.
