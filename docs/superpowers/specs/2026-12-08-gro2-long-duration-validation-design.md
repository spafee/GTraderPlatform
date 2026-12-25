# GRO2 Persistent Worker Soak Design

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

## Intent

Measure memory, queue behavior, durable route service and retained bytes while
one simulated Execution storage worker keeps its GRO2 route writer alive over
many Ready/Claim pairs and automatic continuation rotations. The existing
retained-history benchmark starts a fresh process per trial; it cannot show
growth during one worker's lifetime.

## Boundaries

- Offline and simulated only. Reuse the existing Causal owner, storage worker,
  GRO2 Ready/Claim validation, Unknown-before-Gateway ordering, and automatic
  rotation path. Do not bypass evidence checks or change ACK semantics.
- Keep one `AsyncPartitionStorageOwnerV1`, its worker-owned
  `Grc2RouteOutboxV1`, and one simulated Gateway alive for a complete soak.
- `OwnerCausalExecutionLoopV1` holds at most eight commands. Recreate only
  this bounded owner adapter between batches while retaining the storage
  worker, route object, journals, risk state, projection, commit gate, and
  Gateway. A fresh executor can start at the next producer sequence after the
  preceding adapter drains; verify this transition with the full owner flow
  before relying on it. Include batch boundary gaps in elapsed-time and
  offered-load reporting.
- Make every route use a distinct durable QD1 candidate and preloaded OMS
  order, with fixed lot/price/session values. The workload producer offers at
  a fixed monotonic schedule, tracks accepted, completed and backpressured
  commands, and stops at either the duration or explicit pair cap.
- Use a fixed active-segment size so a deterministic contract run crosses
  multiple rotations. Bound temporary storage by a conservative pair cap and
  verify actual fixture-directory bytes at each sample and before exit.
- A retained continuation is valid only for `RecoverExisting` storage startup.
  Bootstrap its genesis/retirement metadata before the measured worker starts,
  then use `CausalRecoveryV1` to restore the state and activate that worker.
  Exclude bootstrap and recovery from the steady measurement window, and keep
  the same storage worker alive from recovery activation through all measured
  pairs. Do not relax the storage-mode validation to make the fixture easier.

## Evidence

The fixture emits timestamped samples with completed pairs, owner backlog,
storage request depth, rotations, Ready/Claim worker service and fsync time,
GRO2 logical offsets, GRO2 read bytes, successful route-frame write syscall
bytes, successful frame fsyncs, active `.gro2` file-size growth after each
successful frame fsync, and total fixture bytes retained. Test-only counters
attribute active route-frame writes and synced file growth; they do not measure
directory/manifest writes, filesystem metadata, block-layer traffic, or device
write amplification. The external sampler adds process RSS
and records source revision, binary SHA-256, OS, compiler, build type,
workload, offered rate, duration, pair cap, temporary-storage cap, and sample
interval. RSS samples are observed resident memory, not owner-only usage or a
guaranteed process high-water mark. File growth is retained physical data, not
device write amplification.

The deterministic CTest contract uses a small fixed pair count and checks
logical offsets, exact Ready/Unknown acknowledgements, unique simulated
Gateway handoff, repeated rotation, bounded queues/storage, and successful
recovery of the completed route history. The offline soak then runs at least
two durations with an identical offered rate and preserves every raw sample.
The report classifies RSS and backlog trend as stable, growing, or
inconclusive; short runs do not imply 7x24-hour stability.

The first persistent-worker contract now uses twelve distinct durable QD1
candidates and OMS orders. It activates a retained writer through
`CausalRecoveryV1`, keeps one storage worker and Gateway alive while replacing
the bounded causal adapter at each producer sequence, and verifies recovered
Ready/Unknown records after repeated one-frame segment rotations. The fixture
now accepts duration and offered-pair-rate parameters and schedules one pair at
a time. Per-pair samples include queue wait, worker service and fsync intervals,
pread calls/bytes, logical route offset, retained fixture bytes, queue depths,
and rotations. The external sampler records process RSS and binary/host/build
metadata with raw JSONL.

Same-rate 60 s and 120 s trials at 1 pair/s completed with zero storage backlog.
Each Ready/Claim pair recorded two frame writes, two successful fsyncs, 808
bytes written and 808 bytes of active-file growth, with zero attribution errors.
Totals were 48,480 bytes across 120 syncs and 96,960 bytes across 240 syncs;
these match the logical route-frame bytes. Combined Ready/Claim service time
rose across each trial; the 120 s trial ended with 4.3 s schedule lag. Sampled
RSS remains inconclusive. File-level route-frame attribution is now measured;
metadata and device-layer write amplification remain outside the measurement.

## Decisions and tradeoffs

The causal owner adapter's eight-command bound is retained as an existing
contract. Recreating that adapter between bounded batches adds small control
plane overhead, so the report exposes batch boundaries and wall-clock gaps.
The measured storage worker and route writer remain continuous; a run is
invalid if worker identity changes. Route generation, startup, and recovery
setup are reported separately from the steady measurement window.
