# GRO2 Paired Steady-State Read

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

Expose the Ready record and its current state from one complete WAL
verification. Use this read at GRC2 authority boundaries where the same
operation currently asks for status and record separately.

- [x] Cover Ready, Unknown, Missing, and corrupted history. Count the
  historical frames read by a single paired lookup.
- [x] Use the paired observation before and after Claim proof checks and
  for session-bound Unknown evidence. Keep independent validation across
  reservation, append, settlement capture, and publication.
- [x] Run local replay, wrong-session, rotation, and correction regressions in
  Debug and Release at candidate HEAD `fc5f686c436660f38097257c18dc921b5f760255`.
  `gro2_wal_v1` passed 1/1 in each configuration; the focused route/owner
  recovery set passed 11/11 in each configuration on AppleClang 21/macOS.
- [x] Run the exact candidate through hosted Linux/macOS Debug/Release
  matrices. At exact HEAD `fc5f686c436660f38097257c18dc921b5f760255`, both push and
  PR workflows passed Ubuntu 24.04 and macOS 15 Debug/Release (8 listed checks
  total, including duplicate push/PR jobs). PR #282 remains Draft with no
  formal review; those integration gates remain open.
- [x] Compare the existing route-history workload on the base and candidate at
  multiple history lengths. Release runs used base `ed75fc7` and candidate
  `fc5f686`, one warm-up and three measured runs per binary at 128, 512 and
  2,048 history pairs. Raw samples, source revisions, binary SHA values and
  host metadata are in
  `artifacts/gro2-retained-segment-sweep/2026-12-08-paired-read-comparison/release-report.json`.
  At 2,048 pairs Claim service P50 was 2.85 ms on the base and 2.45 ms on the
  candidate; at 128 and 512 pairs the differences were small. Each percentile
  uses three samples, so P99/P99.9 are maxima; scheduler outliers are visible in
  batch-ack samples. This is a local diagnostic comparison, not an SLO.

The comparison ran on AppleClang 21 / macOS Release. It does not complete the
formal review acceptance. The local regressions cover
Replay, wrong-session, automatic rotation, and active/successive/recovered
correction cases. Hosted CI is green at the exact candidate HEAD; formal review
is still absent.
