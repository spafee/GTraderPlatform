# Offline Ownership Fencing Simulation Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make Issue #4's ownership/epoch failover and stale-writer rules executable in an isolated offline simulator.

**Architecture:** A separate C++20 library stores one scope's authority transitions and fenced effects in a single local durable log. Every operation takes a fresh lock, reloads the log, checks owner/term and syncs its own frame before success; process lifetime never owns the lock. The library is deliberately not wired into live Ingress or retirement paths.

**Tech Stack:** C++20, POSIX open/flock/pread/write/fsync, CMake/CTest.

**Spec:** `docs/superpowers/specs/2026-11-29-cross-host-fencing-simulation-design.md`

## Global Constraints

- Offline logical nodes only; no production HA, venue ACK, order, WAL deletion or live path integration.
- One `(tenant, producer, partition)` scope per log; no wall-clock lease or automatic failure detector.
- `Applied` only after file fsync; a missing ACK may still leave an effect that must replay by operation ID.
- Keep existing CI gates and require exact-head four-matrix CI before merge.

## Review Focus

- A still-live old process submits after reassignment: return `Fenced` after reloading the durable term.
- Same operation ID in a newer term: same payload is `Replay`, changed payload is `Conflict`.
- Complete corrupt frame after a valid prefix: fail closed rather than recover that prefix as current.
- Missing or replaced pathname after construction: no successful ACK and
  `Unavailable`; a moved old inode may contain an unacknowledged frame.
- Failed or uncertain fsync: no `Applied`/token ACK; recover exact surviving frames and idempotently retry.
- Two threads using one object: an uncertain sync poisons it before a queued operation can grant or submit.

---

### Task 1: Durable authority and fenced receiver

**Files:**
- Create: `runtime/include/gtrader/runtime/simulated_epoch_fence_v1.hpp`
- Create: `runtime/src/simulated_epoch_fence_v1.cpp`
- Create: `tests/simulated_epoch_fence_v1_test.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- `SimulatedFenceScopeV1 {uint64_t tenant_id, producer_id, partition_key}` and `SimulatedFenceTokenV1 {scope, term, owner_id}`.
- `enum class SimulatedFenceOpenV1 {CreateNew, RecoverExisting}`.
- `enum class SimulatedFenceSubmitV1 {Applied, Replay, Fenced, Conflict, Unavailable}`.
- `SimulatedEpochFenceV1(path, scope, open_mode, sync_hook={})`; `std::optional<SimulatedFenceTokenV1> grant(uint64_t owner_id)`; `SimulatedFenceSubmitV1 submit(token, uint64_t operation_id, std::string_view payload)`; `std::optional<SimulatedFenceSnapshotV1> snapshot()` with term, owner and effect count.
- `sync_hook` is `std::function<int(int)>` and replaces only the file fsync call for fault tests; `write_hook` is `std::function<ssize_t(int,const void*,size_t,off_t)>` and replaces `pwrite` for short-write faults. Directory sync always uses the real syscall.

- [ ] **Step 1: Write a failing test.** New log grants owner A term 1, applies operation 7 once, replays identical operation, rejects changed payload, grants owner B term 2, fences A, and replays operation 7 under B. Assert snapshot term/owner/effect count and repeat after `RecoverExisting`.
- [ ] **Step 2: Run the targeted test and verify it fails.** Configure and build only `gtrader_simulated_epoch_fence_v1_test`; expect missing target or symbol before implementation.
- [ ] **Step 3: Implement the API and wire the test target.** Encode bounded length/version/CRC/commit frames for genesis, grant and effect. Use full payload bytes (1–1024), nonzero owner and operation IDs, checked term increment and per-operation lock/reload. Create exclusively; existing recovery never creates. Reject wrong scope, complete corruption and path identity drift. Truncate and sync only an incomplete final frame. Each successful mutation syncs its file before return. Destructor does not perform a durable operation.
- [ ] **Step 4: Run the targeted test.** Expected: pass on macOS Debug and Release.
- [ ] **Step 5: Commit task-owned files.** Commit this self-contained protocol/test slice.

### Task 2: Failure and concurrent-owner acceptance

**Files:**
- Modify: `tests/simulated_epoch_fence_v1_test.cpp`
- Modify: `runtime/src/simulated_epoch_fence_v1.cpp` only if an acceptance test exposes a defect.
- Create: `docs/verification/2026-11-29-offline-fencing-simulation.md`

**Interfaces:** Uses Task 1's API and wire format; no API expansion unless required by a demonstrated fault.

- [ ] **Step 1: Write failing acceptance tests.** Fork two child processes against one log. Hold old process alive, reassign in the other process, resume old process and assert `Fenced`; separately race effect versus reassignment and assert the log order determines the result. Inject sync failure after frame write, reopen and retry the same ID; assert either one recovered effect and `Replay`, or no effect and one `Applied`, never two. Corrupt a complete frame, tear a final frame, and replace the pathname during injected sync; assert specified fail-closed outcomes.
- [ ] **Step 1a: Prove object-level fail-closed.** Queue a grant in another thread while an effect sync hook is paused, then fail that sync; the grant must not return a token. Check an inherited object refuses operations after fork.
- [ ] **Step 2: Run targeted tests to observe failures.** Record the failing case(s); do not weaken assertions to fit an implementation.
- [ ] **Step 3: Fix the observed protocol defects and document limits.** In particular, a failed sync closes the current operation; recovery rechecks the exact log and named file identity. Note that the single local file/lock models a linearizable authority and receiver but does not provide cross-host fencing.
- [ ] **Step 4: Run full local Debug and Release CMake/CTest.** Record actual commands, SHA and test totals in the verification document; distinguish simulated fault results from production claims.
- [ ] **Step 5: Commit task-owned changes.** Push and open a Draft PR after independent review. Keep Draft while exact-head CI jobs do not run; merge only after review, exact-head CI and post-merge main CI requirements can be met.
