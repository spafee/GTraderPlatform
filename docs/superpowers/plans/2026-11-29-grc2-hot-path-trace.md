# GRC2 Hot-Path Trace Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Produce reproducible Ubuntu thread-level syscall evidence for the existing simulated GRC2 business-thread route path.

**Architecture:** Test-only markers delimit owner-thread calls in the existing integration fixture. A separate Python checker runs `strace -ff`, parses per-thread files and rejects storage syscalls inside those windows, while a deliberate injected open proves the checker can fail.

**Tech Stack:** C++20, Python 3, strace, CMake/CTest, GitHub Actions.

**Spec:** `docs/superpowers/specs/2026-11-29-grc2-hot-path-trace-design.md`

## Global Constraints

- Simulation/offline only; no live order, production Gateway or financial command.
- No production path may emit trace markers or perform new storage I/O.
- Missing `strace`, trace files, expected windows or positive-control rejection fails CI.
- Existing macOS/Linux Debug/Release tests and exact-head plus post-merge gates remain.

## Review Focus

- A worker's legitimate fsync appears in another trace file: owner check ignores it.
- A business owner open/read/write/fsync inside a marked window: checker fails.
- Markers missing due an environment or fixture change: checker fails rather than reporting zero calls.
- An injected open fails the checker while the fixture itself still succeeds.
- A malformed or unfinished marker pair fails closed.

---

### Task 1: Owner-thread trace windows and parser

**Files:** Modify `tests/grc2_route_outbox_v1_test.cpp`; create `tools/check_grc2_hot_path_trace.py` and `tests/grc2_hot_path_trace_parser_test.py`.

**Interfaces:** `GTRADER_TRACE_HOT_PATH=1` enables fixed `GTRADER_HOT_BEGIN`/`GTRADER_HOT_END` stderr writes in a test-only RAII scope. `GTRADER_TRACE_HOT_PATH_INJECT_IO=1` adds one `/dev/null` open inside the first scope. The Python checker exports `check_trace_files(paths, minimum_windows)` and CLI `--binary PATH [--inject]`.

- [x] Write parser tests for clean owner/worker split, owner storage I/O, missing/unbalanced windows and injected open; run them red before the parser exists.
- [x] Add test-only scopes around GRC2 gate submit/completion, projection apply, and route Ready/Claim submissions without changing ordinary fixture assertions.
- [x] Implement strace runner/parser; require the six named windows in order on one owner thread and reject every non-marker syscall in them. Positive-control mode exits nonzero with the classified-projection `/dev/null` open violation.
- [x] Run Python parser tests, macOS focused Debug/Release CTest and `git diff --check`; commit task-owned files.

### Task 2: Ubuntu exact-head CI and evidence

**Files:** Modify `.github/workflows/cpp.yml`; create `docs/verification/2026-11-29-grc2-hot-path-trace.md`.

**Interfaces:** Ubuntu Debug/Release CI runs `python3 tools/check_grc2_hot_path_trace.py --binary build/gtrader_grc2_route_outbox_v1_test --inject` expecting a reported violation, then the clean run expecting success. macOS keeps ordinary CTest; no DTrace claim.

- [x] Add the Linux CI step, installing `strace` only if absent; make the positive control fail CI if the checker unexpectedly accepts it.
- [x] Verify parser self-tests and full local macOS Debug/Release CTest; record current local DTrace privilege limit and exact coverage in verification doc.
- [x] Push a Draft PR linked to #73; inspect actual Ubuntu Debug/Release trace step and all four CTest jobs at exact HEAD, obtain independent review, fix findings, then merge under existing user authorization and check main CI. PR #91's final head `50ca168dcf68f10d9bd77f8483b19428533722fa` passed exact-head PR/push runs `46230456773`/`46230452526`; the independent review fixes and Linux trace results are recorded above. The PR merged as `d8a1fb185ce4dc92b8da54059da59ddeaaa96cf4`, and post-merge main run `46230814157` passed four configurations. Issue #73 update was recorded while open in comments [#7251535485](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7251535485) and [#7254887713](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7254887713); it is now closed and remains unchanged.
