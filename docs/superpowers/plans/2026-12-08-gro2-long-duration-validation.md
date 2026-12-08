# GRO2 Long Duration Memory and Throughput Validation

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
  mark. Device-level write-byte attribution remains unresolved.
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
stayed at zero. Sampled RSS peaks were 10.8 MiB and 11.3 MiB; the report marks
RSS trend inconclusive because both trials are short. Combined Ready+Claim
service median rose from 149 ms to 420 ms in the first/second halves of the
60 s trial and from 284 ms to 832 ms in the 120 s trial. The 120 s run ended
with 7.9 s schedule lag, so this workload does not demonstrate sustained
1-pair/s throughput as history grows. Retained fixture bytes reached 210,054
and 417,174 bytes, respectively. Logical route offsets reached 49,288 and
97,768 bytes. These retained sizes are not device write amplification. GRO2
read counters report pread bytes returned; physical write byte attribution
remains outstanding. Raw samples and the generated report are preserved under
`docs/verification/2026-12-08-gro2-persistent-soak/`.

On the current local source snapshot, full Debug CTest passed 209/209 in
172.19 s and full Release CTest passed 209/209 in 102.75 s. Both include the
persistent-worker contract, retained Host recovery, GRO2 wrong-session/replay,
and correction coverage. The worktree is based on
`ecd1a13c0a4f2cd755d1072bfdc7d39fe68306b0`, the exact-head hosted
Linux/macOS Debug/Release workflow `48030177745` passed all four jobs,
including platform CTest, standalone Runtime, installed consumer, and Linux
owner trace steps. Physical device write-byte attribution remains outstanding.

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
