# Bounded SPSC: two offline consumer domains

## Source and behavior

`BoundedSpscQueueV1<T>` now carries two different business payloads:

| Domain | Consumer | Replaced transport | Authority retained outside queue |
| --- | --- | --- | --- |
| Execution Projection | `OwnedIngressBridgeV1::try_take()` on the projection owner thread | Bridge slots and head/tail indices | Resolver provenance, owner checks, ingress classification and projection |
| EMS simulated Gateway handoff | `GatewayClaimQueueV1::try_pop()` on the Gateway worker thread | Claim slots and head/tail indices | Durable Unknown-before-publish, session matching, consumer admission and close/drain |

The first domain merged in PR #98 at `5ed9190f2d58ecb44568e5a384d45fce1f69a667`;
its post-merge main four-matrix CI passed. The second domain began from that
verified main tree and later merged post-PR #99 main
`b579cbaf31c1d05ed60a1d23276e7df3d7f08188` without conflicts. Fresh
combined-tree macOS Debug and Release full builds and CTest each passed 72/72.
The GRC1/GRC2/Gateway characterization tests passed 4/4
both before and after EMS transport replacement. In the GRC1 fixture, a
reservation is invisible before durable Unknown sync, sync failure leaves no
visible claim, a session-mismatched claim remains queued, and replay/stop
paths retain their existing responses. These checks do not create a venue
ACK.

## Local measurements

The bridge's original and migrated batch samples and caveats are in
`2026-11-29-bounded-spsc-execution-projection.md`. They cover capacity 2 and
1,000 in-process operations per run. The EMS samples and caveats are in
`2026-11-29-bounded-spsc-ems.md`. They cover capacity 1 and one recovered
durable claim per run. Both use separate 100-run raw before/after reports.
The EMS successful Gateway-thread `try_pop()` interval had the same 375 ns
p50 in both local Debug samples; p99 increased from 2,375 ns to 8,083 ns.
There is no general latency improvement claim.

## Owner-window trace gates

The Linux CI trace runs each migrated fixture separately with per-thread
`strace -ff -e trace=%file,%desc`. A deliberately injected `/dev/null` open
inside each window must be rejected before the clean owner window can pass.
The bridge window is `bridge_take_apply`; the Gateway window is
`gateway_claim` around `claims_.try_pop()` on the Gateway worker thread.
Background Outbox worker storage I/O outside those windows is allowed.
Synthetic parser tests also reject missing, malformed, split-thread and
in-window storage traces; local parser tests passed 4/4 and benchmark parser
tests passed 3/3. A local marker-only fixture run emitted exactly one
Gateway claim begin/end pair. On macOS the parser and CTest run locally, but the
Linux syscall trace is a CI-only gate.

Independent read-only whole-branch review found no Critical or Important
code issues. The measured Gateway p99 regression and baseline phase-label
qualification remain explicit above and in the EMS evidence.

## Limits

The queue is volatile transport. Durable journal authority and the
simulation's handoff/ACK boundaries remain in their domain owners. Existing
synchronous APIs and untraced Risk, OMS, EMS and Ingress paths are outside
these two windows. This is two-domain queue reuse, not proof that the full
trading path performs zero storage I/O or that a production Gateway was
migrated. Issue #73 remains open for those remaining paths.
