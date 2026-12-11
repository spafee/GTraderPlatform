# GRC2 Source-bound Unix Ingress Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Use Runtime's source-bound Unix gate in the actual offline GRC2 stream adapter without changing business durability semantics.

**Architecture:** Overload GRC2 worker polling for the bound receiver and share queue handling through a private templated method. Migrate the Unix fixture to the bound overload and retain raw TCP. Test that an envelope mismatch terminates the stream before queue admission, while wrong epoch still reaches GRC2 validation.

**Tech Stack:** C++20, Runtime SourceBoundUnixReceiverV1, CMake/CTest, AF_UNIX.

**Spec:** `docs/superpowers/specs/2026-12-04-grc2-source-bound-unix-ingress-design.md`

## Global Constraints

- Offline/simulated only; no live venue calls or remote unauthenticated TCP claim.
- Existing `poll_worker(StreamMessagePortV1&)` behavior and business epoch/proof checks remain available.
- Independent physical macOS/Linux host experiments remain deferred.

## Review Focus

- A wrong envelope source closes Unix connection and leaves the GRC2 handoff empty.
- A correct envelope with wrong source epoch is still rejected by the business adapter.
- Full queue stops reads before the bound receiver consumes another frame.
- Bound receiver borrowed payload is released after exact copy into a queue slot.
- TCP loopback fixture keeps its current raw-port behavior.

---

### Task 1: Bound Unix overload and route

**Files:** `applications/execution_projection/include/gtrader/execution_projection/grc2_trade_stream_ingress_v1.hpp`, `applications/execution_projection/src/grc2_trade_stream_ingress_v1.cpp`, `tests/grc2_route_outbox_v1_test.cpp`, `docs/architecture/ADR-0019-RUNTIME-MESSAGE-TRANSPORT.md`.

**Interfaces:** `Grc2TradeStreamIngressV1::poll_worker(runtime::SourceBoundUnixReceiverV1&) noexcept` returns existing poll status; private `template<class Port> poll_worker_port(Port&) noexcept` shares reservation and decoding logic.

- [x] Write failing Unix fixture call to the bound overload and assert wrong epoch then valid frame behavior.
- [x] Run focused `grc2_trade_stream_unix_v1` and verify overload is absent.
- [x] Implement overload and shared worker method, map terminal WrongSource to Rejected.
- [x] Add wrong-source fixture with a separate bound receiver; assert repeated Rejected, closed gate and `transfer_one(owner)==Idle`.
- [x] Run Unix/TCP focused tests, local Debug/Release full CTest, update ADR, commit.

### Task 2: Delivery

**Files:** test and verification record.

- [x] Request independent review and repair important findings.
- [x] Push Draft stacked PR after parent PR #199 is reviewed; verify exact-head hosted Linux/macOS Debug/Release.
- [x] Merge parent, retarget/rebase this PR safely, reverify exact head, merge and check main CI under standing authorization.

### Completion evidence (2026-12-09)

- PR #200 (`ac65a26b30dfac2b6e90b719c7d38351a0a6e00c`) is merged at `ea3ca8a2294e03e59606cb661fc97b234430a9cb`; current HEAD contains both the implementation and tests.
- PR description records the red tests, fixed later-frame coverage gap, and an independent review with no Critical/Important findings. GitHub has no formal review object for this PR; the review record is the PR description.
- Exact PR-head push CI passed Ubuntu 24.04/macOS 15 Debug and Release (4/4): https://github.com/spafee/GTraderPlatform/actions/runs/47188910792. A duplicate PR-event run was cancelled; the exact-head push matrix completed successfully.
- Post-merge main CI passed the same four configurations (4/4): https://github.com/spafee/GTraderPlatform/actions/runs/47190638709.
- Earlier implementation checkout ran full local macOS Debug and Release CTest at 140/140 each. On current HEAD, full platform Debug and Release CTest passed 213/213 each; focused `grc2_trade_stream_unix_v1` and `grc2_trade_stream_tcp_v1` passed in both configurations.
- The Unix wrong-source frame closes the bound receiver before GRC2 queue admission; wrong epoch remains a separate business validation. TCP remains on its raw local test path.
- Limits remain: offline/simulated only; same-UID/GID processes can impersonate source IDs; `Queued` is not durable business acknowledgement; TCP is unauthenticated; physical-host validation is deferred.
