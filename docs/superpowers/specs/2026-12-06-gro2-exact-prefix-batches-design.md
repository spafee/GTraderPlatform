# GRO2 exact prefix verification in batches

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

Issue #4 requires detecting modifications anywhere in the old GRO2 prefix
before issuing a durable Ready or Unknown acknowledgement. A local Release
sample with 32,000 frames spent about 111 ms in one prefix verification
and 340 ms in a Ready append. The observed median fsync duration was about
80 µs. The test file was local and already warm.

## Decision

Keep the exact encoded journal bytes in a contiguous byte vector and retain
the decoded Ready plus the two frame offsets per plan in the existing index.
The cached bytes represent the previously verified record sequence. They
are used as the expected side of a comparison that reads the actual file
each time. Recovery still decodes and validates every frame and compares
its canonical encoding before admitting it into the expected sequence.

Use a fixed buffer of 64 frames for each prefix read. Read a partial final
block exactly and compare all bytes. Retry a read interrupted by EINTR.
Treat EOF, a read error, or any difference as unavailable. The newly
appended frame is compared separately before returning the acknowledgement.
The number of validated bytes is still linear in history length.

Preserve all existing verification call sites during Ready, Unknown,
health inspection, and evidence capture. Continue to check the opened
descriptor against the named regular file and compare size and timestamps
around the scan. The descriptor position, write, fsync and post-fsync
checks retain their current order. Cache the new bytes and update the
index only after successful comparison. Cache or index allocation failure
after a durable write withholds the acknowledgement. Recovery releases
the descriptor and lock if allocating the cache or index fails. A normal
append uses amortized vector growth. Uncertain results remain closed for
recovery.

If a validly encoded old frame has changed, comparing it to the cached
original will reject it even when its CRC matches its new contents.
The proof covers the bytes observed by reads and pre/post metadata checks.
A non-cooperating writer can still change bytes during a scan or after the
last check. Advisory locking provides no atomic snapshot or acknowledgement.
The on-disk format and external-send authority stay as before.

## Acceptance

- Preserve existing Ready and Unknown old-prefix corruption regressions,
  plus path replacement, short-write, sync failure, recovery, and mixed frame
  version cases.
- Add a fixture that changes a valid old frame beyond the first read block
  inside the fsync callback, before validation samples timestamps. Keep the
  appended file length and the changed frame's CRC valid. Require failure of the
  original writer's acknowledgement. Verify Ready and Unknown evidence
  offsets remain correct across that boundary and after reopening.
- Use the same fixed preloaded histories and sample count before and after.
  Report full validation, Ready/Unknown append and fsync independently.
  Keep timing outside CTest pass/fail criteria.
- Run exact candidate Linux/macOS Debug and Release checks. Preserve the
  real offline route and owner/worker trace checks.
