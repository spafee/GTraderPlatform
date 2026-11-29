# GRC2 causal admission and recovery: local evidence

Scope: one registered Ingress source, simulated Gateway, offline execution
only. This record does not establish real venue behavior or close Issue #73.

## Business chain

`grc2_causal_flow_v1` uses a persisted GRC1 admission and GRO2 V2 Unknown
route, observes the route through `AsyncSimulatedGatewayV1`, normalizes its
fill through `SimulatedGatewayV1`, classifies it in the shared Ingress writer,
and applies it through the route-bound projection. The limit is 4 lots:

| Step | Risk reserved | Order 901 executed | Position | New hold |
| --- | ---: | ---: | ---: | ---: |
| GRC1 admits A for 4 | 4 | 0 | 0 | A: 4 |
| Gateway fill A for 2 | 2 | 2 | 2 | A: 2 |
| GRC2 admits B for 2 | 4 | 2 | 2 | B: 2 |
| Restart replays GRC1, Ingress, GRC2 | 4 | 2 | 2 | B: 2 |

The test also resubmits B and the exact fill after recovery. Both are replay
receipts; Position stays at 2 lots. `HandoffObserved` is a simulated queue
receipt, not a venue acknowledgement.

## Local commands and results

| Command | Result |
| --- | --- |
| `cmake -S . -B /tmp/gtrader-p04-grc2-debug-20261129 -DCMAKE_BUILD_TYPE=Debug` and `cmake --build /tmp/gtrader-p04-grc2-debug-20261129 -j4` | exit 0 |
| `ctest --test-dir /tmp/gtrader-p04-grc2-debug-20261129 --output-on-failure -j4` | 66/66 passed |
| `cmake -S . -B /tmp/gtrader-p04-grc2-release-20261129 -DCMAKE_BUILD_TYPE=Release` and `cmake --build /tmp/gtrader-p04-grc2-release-20261129 -j4` | exit 0 |
| `ctest --test-dir /tmp/gtrader-p04-grc2-release-20261129 --output-on-failure -j4` | 66/66 passed |
| Debug targeted GRC2 journal, witness, owner, gate, recovery, flow and GRC1 Outbox tests | 7/7 passed |

The targeted tests cover torn/corrupt GRC2 writes and witness, lost owner
receipt, historical cuts beyond WAL, changed predecessor, duplicate fill,
non-economic event, source replacement/truncation and incomplete
classification. These are local CTest results, separate from GitHub CI.

A single local run printed `claim_us=1731`,
`gateway_after_claim_us=0`, `ingress_receipt_us=162`,
`causal_receipt_us=487`, and `recovery_us=1214`. These are elapsed samples
from an offline simulation. `claim_us` includes validation and the durable
Unknown write; `gateway_after_claim_us` measures queue observation after
claim return and was below the timer's microsecond resolution. Neither is a
throughput or latency guarantee.

`dtruss` could not initialize: macOS DTrace requires additional privileges
under the current System Integrity Protection setting. Thread-level syscall
tracing is therefore unverified here. The hot-path guard and owner tests
remain source and unit-test evidence only.

## Acceptance still open

The bounded cross-thread bridge ring, manifest-wide multi-source cuts,
corrections, process-kill validation, real venue recovery and cross-node
fencing remain outside this local slice. PR exact-head four-matrix CI and
post-merge main CI must be recorded separately.
