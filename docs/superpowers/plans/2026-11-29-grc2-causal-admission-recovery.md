# GRC2 Causal Admission and Recovery Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Allow a new Risk/OMS admission after a classified execution releases capacity, while preserving the exact Ingress-before-admission order through crashes and restart.

**Architecture:** Keep GRC1 as an immutable predecessor after quiescence. A single background storage owner serializes active Ingress WAL writes and GRC2 command writes; the business owner only submits value requests and applies asynchronous receipts. Each GRC2 command binds the latest fully applied Ingress source cut. Recovery replays GRC1, then interleaves classified Ingress records and GRC2 commands at their recorded cuts before enabling new submissions or route claims.

**Tech Stack:** C++20, CMake, CTest, POSIX WAL/fsync on macOS and Linux.

**Spec:** `docs/superpowers/specs/2026-11-29-execution-projection-reconciliation-design.md`, runtime flow steps 3–6 and delivery sequence steps 3–5.

## Global Constraints

- Only simulated Gateway and offline source data; no real order or venue ACK.
- Preserve GRC1/GTW/GRO2 bytes and recovery semantics; GRC2 uses a new magic and file.
- Business owner threads perform no storage calls, allocation, or synchronous durability wait.
- A missing, stale, mismatched, or uncertain cut fails closed. An uncommitted command never applies or becomes route eligible.
- Source membership is manifest bound. This plan handles exactly one active source; multiple sources and corrections remain unavailable until a versioned composition exists.
- No GRC1 append after the transition; old GRC1 route claims lose authority before newly freed capacity is visible.

## Review Focus

- Crash after GTW classification but before GRC2 append: restart must replay the fill before preparing the next admission.
- Crash after GRC2 fsync but before owner ACK: restart must replay the command once with the same first result and token.
- Ingress advances beyond the owner cut while GRC2 is prepared: the command must wait or fail closed, never bind the newer bytes to an older projection.
- GRC1 request or Outbox claim still in flight at transition: no fill/admission reorder, no new GRC1 write, and no duplicate route publication.
- Replaced/truncated source or torn GRC2 frame: startup remains unavailable and publishes no fresh claim.

---

### Task 1: Versioned causal command frame

**Files:** Create `applications/trading_sim/include/gtrader/trading_sim/grc2_causal_frame_v1.hpp`, `applications/trading_sim/src/grc2_causal_frame_v1.cpp`, `tests/grc2_causal_frame_v1_test.cpp`; modify `CMakeLists.txt`.

**Interfaces:** `Grc2IdentityV1`, `Grc1PredecessorCutV1`, `Grc2IngressCutV1`, `Grc2SourceAuthorityV1`, `Grc2RecordV1`, `Grc2FrameV1` (380 bytes), `encode_grc2(record)`, `decode_grc2(frame, expected_identity, expected_sequence)`. Frame binds GRC1 predecessor file and final prefix, one Ingress stream/file and classified prefix, exact manifest/registry identity, manifest content checksum, registry prefix CRC, and FNV-1a hashes of `path.string()`, plus the existing `RiskOmsCommandV1`, prepared status and token. Genesis is exactly sequence/bytes/CRC zero with a nonzero stream/file and manifest/registry authority; positive sequence requires positive bytes.

- [x] Write failing tests for round trip, genesis, positive cut, wrong identity/sequence, torn/corrupt frame, noncanonical cuts, and all recordable first results.
- [x] Run the target to confirm red, implement explicit big endian fields/CRC/commit marker, then rerun until green. Debug/Release targeted CTest each 1/1.
- [x] Commit the frame and tests without changing GRC1.

### Task 2: Durable GRC2 log inside one storage owner

**Files:** Create `applications/trading_sim/include/gtrader/trading_sim/grc2_causal_journal_v1.hpp`, corresponding source and test; create `applications/execution_projection/include/gtrader/execution_projection/partition_storage_owner_v1.hpp`, corresponding source/test; modify `CMakeLists.txt`.

**Interfaces:** `Grc2CausalJournalV1::append(record)` returns a durable ACK containing exact frame and prefix CRC, file identity and byte cut; recovery requires an expected GRC2 file identity from a separate durable transition anchor and returns ordered records with those cuts. Create uses `O_EXCL` only, so an existing unanchored file never silently becomes a fresh GRC2 log. `AsyncPartitionStorageOwnerV1` owns the active `ExecutionIngressJournal` and GRC2 journal on one background thread, with bounded rings for Ingress and causal command requests and typed completions. It serializes the current source prefix validation immediately before and after GRC2 append.

- [x] Test partial write, fsync failure, uncertain tail, replacement, wrong predecessor, queue saturation, stop with unresolved IDs, and nonblocking owner submission.
- [x] Implement the shared storage owner and run macOS Debug/Release full build and CTest (63/63 each); commit.
- [x] Persist and verify a transition anchor containing the GRC2 file identity before any GRC2 append; it binds the immutable GRC1 predecessor and source authority. After each GRC2 frame fsync, append and fsync an independent sequence/byte/prefix witness before publishing the owner ACK. Recovery requires that witness and rejects same-inode truncation below it; a complete unwitnessed suffix is validated and witnessed before fresh work. An uncertain or torn suffix stays unavailable.
- [x] Implement the transition anchor and its per-command witness, exact journal/ACK verification, complete-suffix catch-up, and single-file truncation/replacement detection. Debug/Release targeted CTest each 3/3. Shared owner sequencing and owner ACK publication remain open.
- [x] Implement the synchronous storage-thread GRC2 journal and test short write, failed sync without ACK, restart replay, file replacement, corrupted tail, binding mismatch, writer lock, monotone cuts, and recovery capacity. Debug/Release targeted CTest each 2/2. The shared asynchronous owner and its ring/fault tests remain to be done.

### Task 3: Freeze GRC1 and admit only behind a verified cut

**Files:** Modify `applications/trading_sim/include/gtrader/trading_sim/preallocated_risk_oms_v1.hpp`, `applications/trading_sim/src/preallocated_risk_oms_v1.cpp`, `applications/trading_sim/include/gtrader/trading_sim/commit_gate_v1.hpp`, `applications/trading_sim/src/commit_gate_v1.cpp`; create `applications/execution_projection/include/gtrader/execution_projection/grc2_commit_gate_v1.hpp`, corresponding source/test.

**Interfaces:** `CommitGateV1::freeze_for_causal()` returns an immutable GRC1 predecessor cut only if no prepared request or claim lease is in flight. `Grc2CommitGateV1` verifies the current `AppliedIngressCutV1` (or explicit manifest-bound genesis), prepares using a private causal state method, submits to the shared storage owner and applies only its exact durable ACK. A duplicate command returns its original result; a changed payload conflicts.

- [x] Test admit-A/fill-A/admit-B at a limit of A lots, pending GRC1 ACK, claim lease, stale cut, full ring, lost ACK and duplicate command.
- [x] Implement and run Debug/Release targets; commit.

### Task 4: Interleaved startup replay

**Files:** Create `applications/execution_projection/include/gtrader/execution_projection/causal_recovery_v1.hpp`, corresponding source/test; extend `AppliedIngressProjectionV1` with a recovery entry point that publishes a cut only after the final matched prefix.

**Interfaces:** Recovery validates the immutable GRC1 predecessor and exact current source/manifest, replays GRC1, then applies classified Ingress records through each GRC2 bound cut before applying that command; after the last command it applies remaining classified records. It verifies historical GTW prefixes with `ExecutionIngressJournal::validates_complete_prefix_cut` and resolves each economic report to a persisted GRO2 V2 Unknown binding. It enables fresh work only after all records match.

- [x] Test repeated restart, old cut beyond WAL, changed predecessor, admission depending on a later fill, duplicate execution, non-economic event, source replacement/truncation and incomplete classification.
- [x] Implement and run Debug/Release targets; commit.

### Task 5: End-to-end gate and delivery

**Files:** Extend `tests/ingress_projection_bridge_v1_test.cpp` or add `tests/grc2_causal_flow_v1_test.cpp`; update the design spec and PR/Issue evidence.

- [x] Run simulated Gateway → Ingress → Risk/OMS/Position → GRC2 admission → restart replay with exact quantities and no second economic application.
- [x] Run full local Debug/Release CMake build and CTest, thread-level storage syscall tracing where supported, and targeted fault tests. Record command/output separately from CI.
- [x] Request independent read-only review and fix Critical/Important findings. Push Draft PR linked to #73, obtain exact-head Ubuntu/macOS Debug/Release CI, merge under the existing authorization only after CLEAN review/CI, then verify post-merge main CI. PR #85 records an independent whole-branch review that found two Critical and three Important issues; fixes and regression tests are documented in the PR body and verification record. Final exact-head run `46215069534` passed all four Ubuntu/macOS Debug/Release jobs; PR #85 merged as `6d6260040943c5d6557592572a736e7bde3b8311`, whose post-merge main run `46218492985` passed 4/4. Issue #73 was updated while open in comments [#7249341575](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7249341575), [#7249618270](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7249618270), [#7249810933](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7249810933), and [#7250017262](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7250017262). Remaining single-source, transition-intervention, tracing, cross-node, corrections and venue boundaries remain as recorded; this is not full #73 acceptance.
