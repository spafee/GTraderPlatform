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

- [ ] Write failing Unix fixture call to the bound overload and assert wrong epoch then valid frame behavior.
- [ ] Run focused `grc2_trade_stream_unix_v1` and verify overload is absent.
- [ ] Implement overload and shared worker method, map terminal WrongSource to Rejected.
- [ ] Add wrong-source fixture with a separate bound receiver; assert repeated Rejected, closed gate and `transfer_one(owner)==Idle`.
- [ ] Run Unix/TCP focused tests, local Debug/Release full CTest, update ADR, commit.

### Task 2: Delivery

**Files:** test and verification record.

- [ ] Request independent review and repair important findings.
- [ ] Push Draft stacked PR after parent PR #199 is reviewed; verify exact-head hosted Linux/macOS Debug/Release.
- [ ] Merge parent, retarget/rebase this PR safely, reverify exact head, merge and check main CI under standing authorization.
