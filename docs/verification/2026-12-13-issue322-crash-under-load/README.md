# Issue #322 crash-under-load integrity fixture

## Scenario

The offline Host Group child completes one simulated Execution fill, then stalls a second Execution command after its durable decision is accepted but before route storage completes. While that command remains in flight, the independent Strategy owner records 256 consecutive quote decisions. The child notifies the parent only after the final strategy record is durable. The parent sends SIGKILL without requesting owner shutdown or drain.

After the crash, the fixture verifies all 256 quote records and replays each against the recovered journal. It snapshots the strategy journal and GRO2 route journal bytes, recovers the pending Execution command, and verifies both files remain byte-identical. The recovered settlement has source sequence 2 and exactly one fill, so the already completed fill is not duplicated and the pending command does not become an unsupported fill.

## Local evidence

- Base: main `cf26149cece077d492331c4e58587574baa90ca7`.
- Build: clean Release configure and build of `gtrader_grc2_route_outbox_v1_test`.
- Binary SHA-256: `99440829e3c41817314cd5e384448dee903903c19794bc86b4b933f6e5bc0340`.
- CTest: original `trading_application_host_group_process_crash_v1` and new `trading_application_host_group_process_crash_under_load_v1` passed (2/2).
- The new process-crash-under-load scenario passed six consecutive direct runs after implementation, including five captured in `repeated-runs.txt`.
- `git diff --check` passed.

Each run reported 256 durable quote records, a 70,932-byte strategy journal, an 808-byte GRO2 route journal and one recovered fill.

## Scope limits

This test exercises independent Strategy load while an Execution persistence request is in flight. It does not claim sustained high-rate appends to the same GRO2 WAL, multiple Execution owners, queue saturation, cross-platform crash equivalence, or production behavior. Those broader performance and recovery checks remain open in Issue #322.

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
