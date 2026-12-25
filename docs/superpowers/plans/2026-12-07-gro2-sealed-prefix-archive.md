# GRO2 Sealed Prefix Archive Implementation Plan

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

> **For agentic workers:** Use superpowers:executing-plans for this plan.

**Goal** Export a checkpointed GRO2 cut as ordered, bounded files and verify the original bytes after closing the WAL.

**Architecture** A cold-path publisher verifies a retained G2P1 checkpoint against its locked WAL, copies the exact prefix into a fresh directory, and writes a G2A1 catalog. The catalog records the original cut and the ordered segment identities and SHA-256 digests. Sync segment files and the catalog before syncing the archive directory and its parent. Return the independently retainable receipt after verification. Archive readers verify against a retained receipt and read every segment.

**Tech stack** C++20, existing Runtime SHA-256 and journal I/O, POSIX file descriptors and CTest.

**Handoff** Issue #4, approved GRO2 long-history performance work, with exact old-history verification as the baseline.

## Constraints

Use an absolute normalized new archive directory under an already durable,
stable parent. The caller controls the target path through publication and
serializes the WAL owner operations. Segment size is 1 to 16,384 frames. A
segment holds that many frames except at the final cut. Verification allocates
one segment data buffer plus catalog and file metadata proportional to the
segment count.
The source WAL retains its full byte image, including cuts beyond the macOS
one-shot SHA-256 length. Production continues to use the exact Claim gate.

The receipt must be retained independently of the catalog. A new directory
can contain partial diagnostic files after any failed publication, and a
caller needs a successful receipt to reopen an archive. The durability
contract uses local filesystem sync semantics. Neither grouping nor read-only
modes attest that an old file remains readable at a later Claim.

## Implementation

- [x] Add a failing WAL fixture that seals nine frames into groups of four, four
  and one. Append before archive publication to preserve an unarchived
  tenth frame. Compare the concatenated segment bytes to the source cut.
  Verify after closing the source and from a child process.
- [x] Write the G2A1 catalog with an 80-byte fixed header. Use big-endian
  integers, with segment frame limit, source device, inode, byte cut and
  segment count starting at byte eight, and the source digest at byte 48.
  Each ordered 48-byte entry contains device, inode and SHA-256.
- [x] Implement `publish_gro2_segment_archive_v1` and
  `verify_gro2_segment_archive_v1` in the existing GRO2 WAL module. Bind
  the directory, catalog and segments to their local file identities. Read
  with descriptor-relative names and check metadata stability around each
  exact read and again after the last read. Compare the independently
  retained catalog image and every segment digest.
- [x] Exercise reordered receipt entries, same-length canonical record
  rewrites, equivalent-byte replacement, catalog corruption, source and
  archive suffix boundaries and native short writes of both data and catalog. A failed publication
  keeps the source intact. Cold operations reject owner I/O guard entry.

## Acceptance

Build Debug and Release and verify focused WAL, Claim and wrong-session
recovery. Combine with the installed Runtime Host branch and verify the
exact hosted Linux/macOS Debug/Release matrix. Before a future Claim gate
change, demonstrate equivalent detection of old data and I/O faults across
the complete seal, catalog publication, active segment transition and
recovery lifecycle. This patch supplies the archive validation baseline.
