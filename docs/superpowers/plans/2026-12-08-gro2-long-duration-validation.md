# GRO2 Long Duration Memory and Throughput Validation

**Goal** Measure whether a persistent simulated GRO2 route worker reaches a
stable resource profile under a fixed, repeatable workload. Existing
`route-retained-history` runs seed history and perform recovery in a fresh
process; their maximum RSS does not measure growth during sustained operation.

**Boundary** Offline/simulated only. Preserve the full historical integrity,
durable acknowledgement, Claim and Unknown gates. This plan adds measurement
and fixture coverage only; it does not authorize changing the WAL trust model,
removing historical reads, or setting an SLO before a baseline exists.

## Implementation and evidence

- [ ] Add a deterministic long-run fixture mode that keeps one worker and its
  route objects alive while submitting a fixed Ready/Claim workload across
  repeated segment rotations. Include an explicit stop condition and bounded
  temporary storage. Assert logical offsets, acknowledgements, no duplicate
  simulated Gateway handoff, and successful recovery at selected checkpoints.
- [ ] Add a sampler that records timestamped process RSS, completed pairs,
  backlog/queue depth, rotation count, worker service time, and logical/physical
  bytes read and written. Record raw samples, binary SHA, host, compiler,
  build mode, workload and sampling interval. Report observed peak and trend;
  distinguish process RSS from owner-only memory and sampled values from a
  guaranteed high-water mark.
- [ ] Run a short deterministic contract case in tests, then a bounded offline
  soak with at least two durations and the same fixed offered load. Preserve
  all raw samples and report whether memory and backlog stabilize, grow, or
  remain inconclusive. Do not infer 7x24 stability from a short soak.
- [x] Run complete local Debug and Release regressions covering GRO2 replay,
  wrong-session, worker rotation, retained Host recovery and correction recovery.
- [ ] Run exact-head Linux/macOS Debug/Release hosted matrices before marking
  the code change validated.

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
