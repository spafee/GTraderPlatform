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
| Later Gateway fill A for 2 | 2 | 4 | 4 | B: 2 |
| Restart replays GRC1, Ingress, GRC2 | 2 | 4 | 4 | B: 2 |

The test also resubmits B and the exact fill after recovery. Both are replay
receipts; Position stays at 4 lots. `HandoffObserved` is a simulated queue
receipt, not a venue acknowledgement.

## Process Kill window

After two economic fills and GRC2 admission B, the original storage owner
stops. A forked process independently reconstructs GRC1, Ingress, GRC2,
Risk/OMS/Position, then durably classifies non-economic source sequence 3.
The child receives `IngressNoEconomic` but is killed by actual `SIGKILL`
before its business owner applies that completion. The parent verifies the
signal, opens a fresh Source Registry and recovers from the on-disk files.
The recovered applied cut is sequence 3; Position remains 4 lots and Risk
reserved quantity remains 2. This verifies one durable-before-business
crash window. The parent opens fresh journals and rebuilds business state,
but reuses the previously validated in-memory stream, manifest value,
binding and predecessor cut as expected inputs; it does not prove a fully
cold metadata bootstrap, every fsync/ACK window or physical power-loss
behavior.

The independent read-only review found two Critical and three Important
issues. The fixes add an append-only, fsynced GSW2 classified-source high
water mark, a durable GRC1 retirement marker with replay-only startup,
recovery fsync barriers for complete GRC2/anchor records, a live Ingress
capacity bound, and a single-pass historical GTW prefix scan. Tests cover
same-inode rollback to the first fill and to genesis, recovery sync failure,
legacy writable GRC1 restart rejection, bounded capacity after restart,
and a 128-event recovery whose measured GTW reads equal one file length.

## Local commands and results

| Command | Result |
| --- | --- |
| `cmake -S . -B /tmp/gtrader-p04-grc2-debug-20261129 -DCMAKE_BUILD_TYPE=Debug` and `cmake --build /tmp/gtrader-p04-grc2-debug-20261129 -j4` | exit 0 |
| `ctest --test-dir /tmp/gtrader-p04-grc2-debug-20261129 --output-on-failure -j4` | 66/66 passed after review fixes |
| `cmake -S . -B /tmp/gtrader-p04-grc2-release-20261129 -DCMAKE_BUILD_TYPE=Release` and `cmake --build /tmp/gtrader-p04-grc2-release-20261129 -j4` | exit 0 |
| `ctest --test-dir /tmp/gtrader-p04-grc2-release-20261129 --output-on-failure -j4` | 66/66 passed after review fixes |
| Rebuild and rerun `grc2_causal_flow_v1` after the exact `Retired` assertion | Debug 1/1; Release 1/1 passed |
| Debug targeted GRC2 journal, witness, owner, gate, recovery, flow and GRC1 Outbox tests | 7/7 passed |
| Process Kill extension of `grc2_causal_flow_v1`, targeted Debug and Release | 1/1 passed in each configuration; parent observed child SIGKILL and recovered source sequence 3 |

After the Kill test was added, the final source was rebuilt and retested:

| Command | Observed result |
| --- | --- |
| `ctest --test-dir /private/tmp/gtrader-p04-grc2-debug-20261129 --output-on-failure -j2` | 66/66 passed |
| `ctest --test-dir /private/tmp/gtrader-p04-grc2-release-20261129 --output-on-failure -j2` | 66/66 passed |
| `ctest --test-dir /private/tmp/gtrader-p04-grc2-debug-20261129 -R grc2_causal_flow_v1 --repeat until-fail:10 --output-on-failure` | 10 consecutive passes |
| `ctest --test-dir /private/tmp/gtrader-p04-grc2-release-20261129 -R grc2_causal_flow_v1 --repeat until-fail:10 --output-on-failure` | 10 consecutive passes |

One earlier Release `-j4` full run was 65/66: the unchanged
`source_retirement_readiness_v1` test failed its cross-process lock timing
assertion. It passed when run alone (1/1), and the complete Release suite
passed at `-j2` after the final source edit. This is a scheduling-sensitive
local test observation, not GRC2 process-kill evidence.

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

The reviewed GRC1 freeze-to-marker window can cause transition startup to
fail closed if a legacy writer wins the predecessor lock before the marker
is created. No GRC2 command has been acknowledged in that window; a retry
requires operator intervention. The bounded cross-thread bridge ring,
manifest-wide multi-source cuts,
corrections, remaining process-kill windows, real venue recovery and cross-node
fencing remain outside this local slice. PR exact-head four-matrix CI and
post-merge main CI must be recorded separately.
