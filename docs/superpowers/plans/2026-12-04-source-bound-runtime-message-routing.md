# Source-bound Runtime Message Routing Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Bind technical Bus and local Unix stream delivery to configured message sources without changing business durability claims.

**Architecture:** Add a V2 Bus subscription so V1 aggregate layout remains stable. Add a separate worker-owned Unix receiver that checks the OS peer and source envelope before exposing a borrowed frame. Migrate the production Execution trade route and Strategy fixture route; preserve their business checks.

**Tech Stack:** C++20 Runtime SDK, CMake/CTest, macOS and Linux sockets.

**Spec:** `docs/superpowers/specs/2026-12-04-source-bound-runtime-message-routing-design.md`

## Global Constraints

- Simulated/offline only. No live trading or cross-host unauthenticated TCP claim.
- Preserve V1 Bus struct and constructor behavior, GTRM wire format, and business schemas.
- Independent physical macOS/Linux host tests are deferred by user instruction.

## Review Focus

- A full queue for source A must not block source B with the same tenant and kind.
- A full wildcard subscriber matching B must still backpressure B atomically.
- Wrong-source Unix frames must close the connection before exposing a payload.
- Same UID/GID processes are not independent authorities; document that limit.
- Existing unbound TCP port tests must keep their current behavior.

---

### Task 1: Exact-source Bus subscriptions

**Files:** `runtime/include/gtrader/runtime/in_process_message_bus_v1.hpp`, `runtime/src/in_process_message_bus_v1.cpp`, `runtime/tests/in_process_message_bus_v1_test.cpp`, `docs/architecture/ADR-0019-RUNTIME-MESSAGE-TRANSPORT.md`.

**Interfaces:** `MessageBusSubscriptionV2{tenant, kind, capacity, partition_key, producer_id}`; a new `InProcessMessageBusV1(std::span<const MessageBusSubscriptionV2>)`; V1 constructor remains and maps to zero wildcard selectors.

- [x] Write test with source A and B subscribers, fill A, publish B successfully, and assert no-match plus overlapping wildcard atomic backpressure.
- [x] Run `gtrader_in_process_message_bus_v1_test` and verify the test fails for the missing V2 type/constructor.
- [x] Implement V2 matching and V1 translation without changing wire encoding or queue semantics.
- [x] Run the same test and full local Runtime CTest; update ADR.
- [x] Commit reviewed Task 1 files.

### Task 2: Application source routing

**Files:** `applications/execution_projection/src/owner_causal_execution_loop_v1.cpp`, `tests/grc2_causal_flow_v1_test.cpp`, `tests/grc2_route_outbox_v1_test.cpp`.

**Interfaces:** Use Task 1 V2 subscriptions with exact `stream_.partition_key` and `stream_.producer_id` or quote fixture source fields.

- [x] Add wrong-source fixture assertions for `NoSubscriber`; inspect the production loop's existing mapping of non-`Published` to `Fatal`.
- [x] Run applicable tests and verify the wrong-source fixture fails.
- [x] Migrate exact selectors in production Execution route and Strategy/Execution fixtures.
- [x] Run applicable tests and full local Debug CTest.
- [x] Commit reviewed Task 2 files.

### Task 3: Scoped Unix receiver

**Files:** new `runtime/include/gtrader/runtime/source_bound_unix_receiver_v1.hpp`, new `runtime/src/source_bound_unix_receiver_v1.cpp`, new `runtime/tests/source_bound_unix_receiver_v1_test.cpp`, `runtime/CMakeLists.txt`, `runtime/README.md`.

**Interfaces:** A receive-only object adopts and owns a connected AF_UNIX descriptor after UID/GID verification, exposes `poll_receive()` and `release_received()`, and reports `WrongSource` while closing on envelope mismatch. Existing `StreamMessagePortV1` API is unchanged.

- [x] Write failing real socket tests for correct peer/source, wrong expected credentials, wrong source close, borrowed frame lifetime, and hot-path rejection.
- [x] Run focused test and verify expected failure.
- [x] Implement ownership, credential verification, and envelope gate; never expose wrong-source payload.
- [x] Run focused test and full local CTest on macOS Debug/Release.
- [x] Commit reviewed Task 3 files.

### Task 4: Delivery

**Files:** design and plan docs, verification record.

- [x] Review changed code and evidence; repair findings.
- [x] Push PR, verify exact-head Linux/macOS Debug/Release CI, then merge under standing authorization.
- [x] Verify post-merge main CI and record remaining cross-host and business authority limits.

### Completion evidence (2026-12-09)

- Current source is descendant of merged PR #199 head `a8a31ca65feee120572dde2479a7ea8d572fcff9` and merge commit `49cec98269614ca310bb294ce95ae5700d68a2e1`.
- Rebuilt the current checkout with AppleClang 21, macOS arm64, `BUILD_TESTING=ON`. Debug full platform CTest passed 213/213, including focused `source_bound_unix_receiver_v1` (test 212).
- Release full platform CTest passed 213/213 serially, including `source_bound_unix_receiver_v1`. An initial `-j2` run had one unrelated `owner_durable_boundary_v1` assertion failure (212/213); that test passed on isolated rerun and in the subsequent full serial run.
- Exact PR-head CI for `a8a31ca` passed Ubuntu 24.04 and macOS 15 in Debug and Release (4/4). Post-merge main CI for `49cec98` passed the same four configurations (4/4).
- Independent review found no remaining actionable issue after fixes. PR #199 is merged.
- Limits remain: physical macOS/Linux host-to-host validation is deferred; same-UID/GID processes can impersonate source IDs; TCP is not authenticated across hosts; this technical delivery gate does not establish business acknowledgement or durable authority.
