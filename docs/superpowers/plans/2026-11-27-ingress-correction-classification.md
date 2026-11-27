# Durable Raw Correction Classification Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task by task. Steps use checkbox syntax for tracking.

**Goal:** Allow Ingress to durably classify a raw correction after its exact logical GTC2 record is committed, so its physical classified watermark can catch up without claiming OMS, Risk or Position application.

**Architecture:** Append a new GTW version-6 classification frame to the same WAL. The frame refers to an existing raw correction by producer sequence, source event and correction ID and binds the observed GTC2 device/inode/byte cut. It consumes no new producer sequence. Recovery validates frame order and identities, syncs a surviving complete classification frame before reporting a classified watermark, and reconstructs the contiguous watermark across later already classified trade/cancel/non-economic records. A missing or changed GTC2 remains a separate external-evidence failure in consumer/barrier checks.

Every successful GTW append records a full-file cut. Later writes and classification first verify that observed cut, then compare the exact appended frame after fsync before advancing it. GTC2 classification also fsyncs and compares the exact logical correction frames against disk before binding their device, inode and byte cut.

**Tech Stack:** C++20, existing GTW/GTC2 append-only formats, POSIX fsync, CMake/CTest on macOS and Ubuntu.

**Spec:** `docs/architecture/ADR-0017-SOURCE-RETIREMENT-BARRIER.md` and `docs/architecture/ADR-0007-EXECUTION-CORRECTION-CONTRACT.md`.

## Global constraints

- Classification means durable interpretation of a raw input; it is not BusinessApplied, consumer checkpoint, upstream ACK or terminal proof.
- GTW versions 1–5 remain readable. A raw correction without a classification frame retains the old `durable > classified` behavior.
- No venue adapter or live trading action is added.

## Review focus

- A classification marker cannot exist before or without the exact raw correction and committed GTC2 event.
- Replaying a marker is idempotent; a changed event or GTC2 identity is a conflict.
- A marker after a later business event advances the contiguous classified watermark over that event, but never over an unclassified raw correction or a pending business record.
- Torn/CRC-invalid markers and uncertain fsync never return a false confirmed classification; recovery of an intact unconfirmed marker requires a successful fsync.
- GTW recovery must not treat the marker as a new producer sequence or duplicate economic fact.

### Task 1: GTW6 marker and recovery

**Files:**
- Modify: `applications/execution_ingress/include/gtrader/execution/ingress_journal.hpp`
- Modify: `applications/execution_ingress/src/ingress_journal.cpp`
- Modify: `applications/position_projection/src/position_delta_projection_v2.cpp`
- Modify: `applications/position_projection/src/durable_position_checkpoint_v1.cpp`
- Create: `tests/ingress_correction_classification_test.cpp`
- Modify: `tests/multi_source_correction_projection_test.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Produce `RawCorrectionClassificationStatusV1 { Classified, Replay, MissingRaw, EvidenceUnavailable, IdentityConflict, IoError, NotHealthy }`.
- Produce `ExecutionIngressJournal::classify_raw_correction(const ExecutionCorrectionV2&, const DurableCorrectionJournalV2&) -> RawCorrectionClassificationStatusV1`.
- GTW6 frame stores stream epoch, marker kind, raw producer sequence, source event ID, correction ID, and GTC2 `(device,inode,byte position)` with length/version/CRC/commit marker.

- [x] Write failing tests for raw correction before GTC2 (`EvidenceUnavailable`), exact committed GTC2 classification, unchanged raw durable watermark, replay, later ordinary event, restart and a second pending raw correction.
- [x] Write failing tests for wrong GTC2 event or replacement inode, torn marker and injected marker fsync failure followed by restart with intact/lost frame.
- [x] Run the focused target and record RED.
- [x] Implement GTW6 encode/decode, strict recovery validation, marker append/fsync and contiguous watermark reconstruction. Recheck both named GTW and GTC2 identities before returning Classified.
- [x] Preserve same-source Position V2 and GPC1 reads after classification and a later ordinary event; a successor-epoch correction targeting old history remains a separate cross-source projection task.
- [x] Run focused and full macOS Debug/Release CTest, request review, fix important findings and commit task-owned files.

### Task 2: Barrier integration (later ADR-0017 plan)

The retirement barrier must separately verify the GTW6-bound GTC2 cut, GTR2/OMS result, Risk and Position checkpoints, and producer close. This plan does not enable source retirement.
