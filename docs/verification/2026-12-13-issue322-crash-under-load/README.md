# Issue #322 route-WAL crash-under-load fixture

## Scenario

The offline Host Group starts with 128 complete Ready/Unknown pairs in its Execution route WAL. Its Execution storage owner durably appends plan 86's Ready frame, then a test-only write hook writes one byte of that plan's Unknown frame and blocks before the frame can complete. While the route writer is blocked, the separate Strategy owner durably records 256 consecutive quote decisions in the same Host Group. The child notifies its parent after all 256 Strategy records are durable; the parent sends SIGKILL without requesting owner shutdown or drain.

After the crash, the route WAL is one byte past a complete-frame boundary. Reopening it returns `UncertainTail` and unhealthy. The fixture explicitly removes only that one torn byte, then verifies the route WAL is healthy, every seeded Ready/Unknown pair remains, plan 86's complete Ready remains, and its Unknown state is false. Settlement recovery reaches source sequence 1 with zero fills, so the incomplete route claim never becomes a simulated fill. All 256 Strategy decisions recover and replay unchanged.

The repaired route WAL is 103,828 bytes: 128 history pairs (256 frames) plus plan 86's complete Ready frame. Immediately after the crash and before repair it is one byte larger.

## Local evidence

- Base: main `cf26149cece077d492331c4e58587574baa90ca7`.
- Candidate head: `4baad79991a0d60be6651709891a09479847b3db`.
- Build: Release target build of `gtrader_grc2_route_outbox_v1_test` passed.
- Binary SHA-256: `aafe54ba3581246be37e52131a3c5e80186ff184efd99e3282f8eddca0a75bd2`.
- CTest: Host Group process crash and crash-under-load passed (2/2).
- The exact crash-under-load scenario passed five consecutive direct runs; output is recorded in `repeated-runs.txt`.
- `git diff --check` passed.

Each run reported 256 durable quote records, a 70,932-byte Strategy journal, 128 route history pairs, a one-byte torn route-WAL tail, a 103,828-byte repaired route WAL, and zero recovered fills.

## Scope limits

This validates one same-Host route-WAL append failure while a Strategy journal persists a finite 256-record workload. It does not measure sustained throughput, queue saturation, multiple Execution owners, cross-platform crash equivalence, production behavior, or the full Issue #322 history × load × duration matrix. The explicit tail removal is test repair to verify the complete prefix; the unrepaired WAL itself remains fail-closed as `UncertainTail`.

## Reproduction

```sh
cmake -S . -B build-issue322-crash-load -DCMAKE_BUILD_TYPE=Release
cmake --build build-issue322-crash-load --target gtrader_grc2_route_outbox_v1_test --parallel 4
ctest --test-dir build-issue322-crash-load \
  -R 'trading_application_host_group_process_crash(_under_load)?_v1' \
  --output-on-failure
./build-issue322-crash-load/gtrader_grc2_route_outbox_v1_test \
  owner-loop-group-process-crash-under-load
```
