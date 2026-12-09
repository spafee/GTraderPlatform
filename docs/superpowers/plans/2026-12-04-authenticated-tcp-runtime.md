# Authenticated TCP Runtime Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Authenticate one configured source over TCP before a frame can enter a Runtime worker or the GRC2 ingress handoff.

**Architecture:** A bounded client/server challenge handshake derives a per-connection HMAC key. A sender wraps each existing GTRM frame with an ordinal and MAC; a receiver verifies both before exposing the original borrowed message. The GRC2 adapter consumes the authenticated receiver through its existing bounded queue.

**Tech Stack:** C++20, POSIX TCP sockets, CommonCrypto and Security.framework on macOS, OpenSSL Crypto and `getrandom` on Linux, CMake/CTest.

**Spec:** `docs/superpowers/specs/2026-12-04-authenticated-tcp-runtime-design.md`

## Global Constraints

- Offline and simulated routes only; no live orders.
- Existing GTRM, Unix gate and raw offline stream APIs keep their wire and source contracts.
- Handshake and frame processing reject owner-hot-path calls and consume/close the descriptor on failure.
- A frame is authenticated transport evidence, not a business acknowledgement or fencing proof.
- Independent physical-host testing is deferred by the operator.

## Review Focus

- A TCP peer sends app data before proving the server MAC: reject without exposing it.
- A sender loses a connection after a partial frame: never reuse that connection or call the send a business success.
- A valid MAC carries the wrong source epoch: GRC2 rejects before owner handoff.
- A held borrowed frame causes backpressure: do not read or skip the next ordinal.
- The crypto backend or CSPRNG is absent: no unauthenticated fallback.

## Files and interfaces

- `runtime/include/gtrader/runtime/authenticated_tcp_port_v1.hpp`: source/key configuration and `AuthenticatedTcpSenderV1` / `AuthenticatedTcpReceiverV1` worker APIs, with a consumed connected descriptor and monotonic timeout.
- `runtime/src/tcp_auth_crypto_v1.cpp` and internal header: OS randomness, HMAC-SHA-256, constant-time comparison and key clearing.
- `runtime/src/authenticated_tcp_handshake_v1.cpp`: fixed ATC1/ATR1/ATF1 GTRM handshake and session key derivation.
- `runtime/src/authenticated_tcp_port_v1.cpp`: ordinal/MAC wrapper around `StreamMessagePortV1`, source binding and borrowed-frame lifecycle.
- `runtime/tests/authenticated_tcp_port_v1_test.cpp`: loopback fixtures and protocol/failure matrix.
- `applications/execution_projection/.../grc2_trade_stream_ingress_v1.{hpp,cpp}` and `tests/grc2_route_outbox_v1_test.cpp`: authenticated receiver overload and no-handoff rejection tests.
- `runtime/CMakeLists.txt`, `runtime/cmake/GTraderRuntimeConfig.cmake.in`, `runtime/README.md`, ADR-0019: build/export and accurate trust boundary.

## Task 1: Crypto and connected-socket preflight

- [x] Add a failing Runtime test for known HMAC, wrong-key comparison, OS nonce generation and absence of a crypto backend.
- [x] Implement the internal crypto functions and AF_INET/AF_INET6 SOCK_STREAM preflight; never accept AF_UNIX as the TCP peer.
- [x] Build and run the focused test on local macOS and compile the no-backend branch. Commit the reviewed change.

## Task 2: Mutual handshake

- [x] Add loopback tests for ATC1/ATR1/ATF1 success, wrong key/scope, timeout, truncated or wrong-order handshake, and hot-path rejection.
- [x] Implement bounded client/server handshake using the exact GTRM kinds, transcript fields and labels in the spec. Return a session key only after both sides finish proof; close the consumed socket on any failure.
- [x] Run the handshake test and installed Runtime consumer. Commit the reviewed change.

## Task 3: Authenticated message wrapper

- [x] Add tests for one and multiple valid messages, original payload preservation, wrong envelope, altered MAC, replayed/out-of-order ordinal, maximum size, send backpressure, held receive slot and ordinal overflow.
- [x] Implement `AuthenticatedTcpSenderV1::queue_send/poll_send` and `AuthenticatedTcpReceiverV1::poll_receive/release_received` with fixed buffers and no callback into business code. Confirm `Sent` remains local socket acceptance.
- [x] Run focused and standalone Debug/Release Runtime suites. Commit the reviewed change.

## Task 4: GRC2 worker handoff

- [x] Add a GRC2 loopback test with a valid authenticated TRP1 frame and a separate wrong key, wrong scope and wrong source epoch path; assert that no rejected frame reaches the owner queue or becomes a BusinessApplied fact.
- [x] Add `Grc2TradeStreamIngressV1::poll_worker(AuthenticatedTcpReceiverV1&)` using the existing reservation and backpressure implementation. Keep raw TCP overload for explicit offline fixtures.
- [x] Run local platform Debug/Release and the installed consumer tests. Commit and push a Draft PR with exact boundary language.

## Task 5: Exact-head verification and integration

- [x] Run the full local Debug/Release platform suites and inspect the exact PR-head Linux/macOS Debug/Release CI matrix.
- [x] Review the diff for credential disclosure, source identity bypass, uncertain send handling and stale source replay. Fix findings and rerun the affected checks.
- [x] Merge only after the tested exact head satisfies the offline acceptance and verify the merged main CI. Keep external authenticated deployment and physical-host HA claims separate.

### Completion evidence (2026-12-09)

- PR #202 exact head `8aa1f0030daa496f8fa90f4083ba9e4f4cb049d6` is merged at `46c4b8b2594443c4a937dccf8613c944ad736eb9`; current HEAD contains the handshake, authenticated frame wrapper, GRC2 overload and tests.
- PR record documents the review finding that exposed the raw port and key, the fix that made both private, and expanded fault injection for payload bounds, partial send, backpressure, held slots, replay, ordinal overflow and GRC2 wrong-scope no-handoff. GitHub has no formal review object; the review record is the PR description.
- Exact PR-head hosted Linux/macOS Debug/Release matrix passed 4/4 (push run https://github.com/spafee/GTraderPlatform/actions/runs/47211692689; PR run https://github.com/spafee/GTraderPlatform/actions/runs/47211701697).
- Post-merge main CI passed Ubuntu 24.04 and macOS 15 Debug/Release (4/4): https://github.com/spafee/GTraderPlatform/actions/runs/47214305646.
- PR records local macOS platform Debug/Release at 144/144 each and installed Runtime consumer coverage. Current HEAD full platform Debug/Release passed 213/213 each; current GRC2 authenticated TCP/Unix focused tests passed in both configurations.
- Limits remain: opt-in offline transport only; TCP is authenticated but not encrypted; key distribution and physical-host attestation/fencing are outside scope; authenticated delivery does not grant business or durable authority.
