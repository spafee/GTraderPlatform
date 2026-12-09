# Stable Source Registry Cut Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task by task. Steps use checkbox syntax for tracking.

**Goal:** Give ADR-0017 retirement publication a versioned, recoverable GTS1 membership cut that detects concurrent registration, file replacement and in-place prefix changes.

**Architecture:** Keep GTS1 append-only and retain its exclusive writer lock. Expose a value snapshot containing the registry file identity, durable byte position, checksum of that prefix and ordered registered entries. The exact verifier is used during publication; the prefix verifier allows a later additive registration to preserve historical evidence. Neither verifier certifies a producer terminal sequence or any consumer state.

**Tech Stack:** C++20, POSIX `fstat`/`lstat`/`pread`/`flock`, CMake/CTest on macOS and Ubuntu.

**Spec:** `docs/architecture/ADR-0017-SOURCE-RETIREMENT-BARRIER.md` (stable observed source cut and immutable prefix paragraphs).

## Global constraints

- Offline simulation only; no venue ACK, live order, physical WAL deletion or production adapter claim.
- Existing GTS1 frames and recoverability stay compatible. A missing or replaced WAL and registry path fail closed.
- Published cut uses the exact registry identity, byte position and membership; historical recovery may accept only a verified immutable prefix with additive registrations.

## Review focus

- Same-size in-place registry edits must invalidate the stored checksum.
- A same-content replacement registry with a new inode must invalidate the cut.
- New registrations must fail an exact cut and preserve a prior prefix cut.
- A torn registry tail that recovery truncates must not certify a cut past the recovered end.
- A registered WAL path replaced after capture must make both verification modes unavailable.

### Task 1: Versioned registry cut API and test

**Files:**
- Modify: `applications/execution_flow/include/gtrader/execution_flow/source_registry.hpp`
- Modify: `applications/execution_flow/src/source_registry.cpp`
- Create: `tests/source_registry_cut_test.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Produce `SourceRegistryCutV1 { version=1, device, inode, byte_size, prefix_crc32, std::vector<RegisteredIngressSourceV1> sources }`.
- Produce `DurableIngressSourceRegistry::capture_cut() -> std::optional<SourceRegistryCutV1>`.
- Produce `DurableIngressSourceRegistry::verify_cut(const SourceRegistryCutV1&, SourceCutMatchMode) -> bool`, where `Exact` requires equal current byte size and membership, and `Prefix` requires the recorded bytes and members to be an unchanged prefix of the current registry.

- [x] Write a test that registers two streams, captures a cut, closes/reopens GTS1, verifies both modes, registers a third stream, rejects Exact and accepts Prefix for the old cut, then captures a new exact cut.
- [x] Extend the test with same-content inode replacement, one-byte same-size edit, registered WAL replacement, torn tail recovery/truncation, and invalid cut version. Each must reject the affected cut.
- [x] Run `cmake --build /tmp/gtrader-retirement-baseline-debug --target gtrader_source_registry_cut_test` and record the expected RED result before implementation.
- [x] Implement capture and verification using the locked GTS1 descriptor, `fstat`/`pread`, path identity checks and a CRC32 of the recorded prefix. Validate every stored registration against the decoded prefix; do not trust an arbitrary caller-supplied member list.
- [x] Make registration and cut operations mutually exclusive within one registry object. Keep external source-list access semantics unchanged; retirement callers must use the copied cut rather than a shared vector reference.
- [ ] Run the focused test, then full Debug and Release local CTest. Request review, fix important findings and commit task-owned files. The implementation and CI are merged; the PR has no formal review record, and the plan does not record the requested local full-suite run.

### Task 2: Integrate the cut into retirement publication

This task belongs to the subsequent ADR-0017 transition plan after terminal, Position and correction evidence interfaces are available. Require `verify_cut(Exact)` before and after transition fsync and `verify_cut(Prefix)` during historical recovery. Do not enable source omission in this plan.

**Completion evidence (2026-12-09 audit):** The registry cut API and focused test were introduced in commit `aaf4145a5318a813d721e1d88eae0ff1bfe891c6`, PR [#43](https://github.com/spafee/GTraderPlatform/pull/43), merged to `main`. Both push and PR workflows passed macOS/Ubuntu Debug/Release. Later retirement consumers use `capture_cut`/`verify_cut`; those integrations remain outside this plan's Task 1. PR #43 has no formal review record, and its recorded evidence does not prove the specified local full Debug/Release CTest run, so the final Task 1 gate remains open.
