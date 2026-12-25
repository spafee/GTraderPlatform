# GRO2 Long Duration Memory and Throughput Validation

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

**Goal** Measure whether a persistent simulated GRO2 route worker reaches a
stable resource profile under a fixed, repeatable workload. Existing
`route-retained-history` runs seed history and perform recovery in a fresh
process; their maximum RSS does not measure growth during sustained operation.

**Boundary** Offline/simulated only. Preserve the full historical integrity,
durable acknowledgement, Claim and Unknown gates. This plan adds measurement
and fixture coverage only; it does not authorize changing the WAL trust model,
removing historical reads, or setting an SLO before a baseline exists.

**Design** See [persistent worker soak design](../specs/2026-12-08-gro2-long-duration-validation-design.md).

## Implementation and evidence

- [x] Add a deterministic long-run fixture mode that keeps one worker and its
  route objects alive while submitting a fixed Ready/Claim workload across
  repeated segment rotations. Include an explicit stop condition and bounded
  temporary storage. Assert logical offsets, acknowledgements, no duplicate
  simulated Gateway handoff, and successful recovery at selected checkpoints.
- [x] Add a sampler that records timestamped process RSS, completed pairs,
  backlog/queue depth, rotation count, worker service time, and logical bytes
  read. Record raw samples, binary SHA, host, compiler, build mode, workload
  and sampling interval. Report observed peak and trend; distinguish process
  RSS from owner-only memory and sampled values from a guaranteed high-water
  mark. Per-frame write syscall bytes and active `.gro2` file growth after
  successful fsync are recorded; filesystem metadata and device-layer writes
  are outside this measurement.
- [x] Run a short deterministic contract case in tests, then a bounded offline
  soak with at least two durations and the same fixed offered load. Preserve
  all raw samples and report whether memory and backlog stabilize, grow, or
  remain inconclusive. Do not infer 7x24 stability from a short soak.
- [x] Run complete local Debug and Release regressions covering GRO2 replay,
  wrong-session, worker rotation, retained Host recovery and correction recovery.
- [x] Run exact-head Linux/macOS Debug/Release hosted matrices before marking
  the code change validated.

### Persistent-worker soak evidence, 2026-12-08

The new `owner-loop-soak <duration-seconds> <pairs-per-second>` scenario keeps
one recovered storage worker and simulated Gateway live while replacing only
the bounded causal adapter. It caps the temporary fixture at 512 MiB, samples
every completed Ready/Claim pair, records logical route offsets, GRO2 pread
bytes, queue depths, rotations, service/fsync timings and fixture bytes, and
checks recovered Ready/Unknown history at shutdown. The external sampler adds
process RSS, binary SHA, compiler, host, build type and the raw JSONL samples.

Same-rate 60 s and 120 s Debug trials at 1 pair/s completed 60/60 and 120/120
pairs, with 119 and 239 complete rotations. Queue depth and unresolved counts
stayed at zero. Sampled RSS peaks were 11.0 MiB and 11.6 MiB; the report marks
RSS trend inconclusive because both trials are short. Combined Ready+Claim
service median rose from 147 ms to 414 ms in the first/second halves of the
60 s trial and from 285 ms to 814 ms in the 120 s trial. The 120 s run ended
with 4.5 s schedule lag, so this workload does not demonstrate sustained
1-pair/s throughput as history grows. Retained fixture bytes reached 210,054
and 417,174 bytes, respectively. Logical route offsets reached 49,288 and
97,768 bytes. GRO2 read counters report pread bytes returned. Worker counters
recorded two frame writes and successful fsyncs per pair: 48,480 bytes over
120 syncs and 96,960 bytes over 240 syncs. Active-file growth matched those
byte totals with zero attribution errors. This excludes directory/manifest
metadata and device-layer write amplification. Raw samples and report are in
`docs/verification/2026-12-08-gro2-persistent-soak/`.

On commit `2f697292df0285cebb087738e5567154580846f0`, full Debug CTest passed
209/209 in 170.17 s and full Release CTest passed 209/209 in 103.29 s. Both include the
persistent-worker contract, retained Host recovery, GRO2 wrong-session/replay,
and correction coverage. The report records the measured source revision,
task diff fingerprint, binary SHA, compiler and host. Exact-head hosted
workflow `48045156461` passed Ubuntu 24.04/macOS 15 × Debug/Release, including
platform tests, standalone Runtime, installed consumer and Linux owner trace
steps. Active route-frame write attribution is complete; filesystem metadata
and device-layer write amplification remain unmeasured.

### Local validation checkpoint, 2026-12-08

At source HEAD `ee1a3cb3b78d3b464d2045099b8129606c5d57fa`, AppleClang 21 on
macOS, the complete project configured and built independently in Debug and
Release. Full CTest passed 208/208 in Debug (166.65 s) and 208/208 in Release
(101.15 s). The suite includes GRO2 WAL, worker rotation, retained Host Group
recovery, wrong-session, correction and broader economic recovery regressions.
This validates the current local snapshot; it does not provide Linux CI,
installed SDK external-consumer evidence, hosted matrices, or the sustained
long-run fixture and memory/backlog measurements defined above.

## Current evidence

The 2026-12-08 extended retained-history samples cover 8,192 to 50,000 history
pairs in fresh processes and report whole-fixture maximum RSS. They establish
history-size scaling for those fixtures only. They do not cover persistent
process growth, fixed offered load, queue stability, or long-duration behavior.

### Extended persistent history and process I/O follow-up

The same Debug binary was run at 1 Ready/Claim pair per second for 60- and
300-second offer windows. Both completed their requested pairs, but the
300-pair run finished 230.57 seconds behind schedule. Pair service median rose
from 278 ms at 60 pairs to 1.356 s at 300 pairs; the 300-pair second-half
median was 2.065 s. The queue stayed empty and sampled RSS was classified
stable within the sampler's tolerance. See
[`soak-analysis.md`](../../verification/2026-12-08-gro2-extended-soak/soak-analysis.md)
and its raw JSONL files for P99/P99.9, disk counters, and scope.

The sampler now records process-accounted disk I/O alongside GRO2 active-frame
write and growth counters, and reports Ready/Claim service, queue, and fsync
latency separately. Repeated 60/120-second process read counts varied sharply
while process write counts matched within each duration; those values include
other fixture files and are not device-layer write-amplification evidence.
Owner-only and network timings, longer-duration/load repetitions, and direct
device-layer attribution remain open.
