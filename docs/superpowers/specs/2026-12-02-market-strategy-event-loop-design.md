# Market Data to Strategy Event Loop

This design addresses the second independent consumer of the common Event Loop in [Issue #5](https://github.com/spafee/GTraderPlatform/issues/5). The existing execution simulation owns the route, fill and projection sequence. The new consumer receives normalized quotes and invokes the existing durable Strategy decision workflow. A Strategy decision can be inspected and replayed through the established QD1 APIs. Route admission remains the responsibility of the existing Risk, OMS and Outbox chain.

## Thread and data ownership

The initial integration supports one configured quote source and one Strategy configuration, with a fixed capacity for quote input and decision output.

| Participant | Responsibility |
| --- | --- |
| Quote producer | Submit the exact normalized quote and evaluation timestamp. Preserve arrival order and retain a quote when the adapter returns backpressure. |
| Strategy owner | Run the existing `InMemoryPartitionEventLoopV1`. Correlate the command envelope with the quote payload, hand the payload to the durable worker, and expose a matching decision completion. |
| Durable Strategy worker | Own the existing `DurableQuoteDecisionV1` writer, the current reference proof and all QD1 storage calls. Resolve each request with the original quote and evaluation time. |

Project files belong to `applications/strategy_sim` with a dependency on `gtrader_partition_runtime`. QD1, quote and reference types keep their existing formats. A completion contains the local submission ID, quote sequence, decision status and reason, optional execution intent value, and a durability classification. Candidate and no-signal outcomes keep their existing QD1 meaning. A route caller that needs a durable candidate receipt uses the existing background receipt query and current reference verification.

## Bounded transitions

The producer endpoint is bound to the configured stream. The executor envelope uses that endpoint's tenant, feed and partition and an adapter-local submission ID starting at one for each instance. The local ID is also the command sequence and event ID. It advances only after the pair has been published. Its scope is dispatch and completion correlation within one adapter instance. The input payload retains the full quote and evaluation timestamp. QD1 continues to own quote identity, quote sequence, epoch and gap validation. Distinct submissions can contain the same or a skipped quote sequence, so exact replay, conflicting content and gaps reach the existing QD1 behavior.

The producer reserves a populated payload slot before submitting its envelope to the existing executor. On a nonaccepted envelope it aborts that slot. On acceptance it publishes the reserved payload. The owner can observe the envelope first and returns `RetryLater` until the payload is published. The producer call must finish before endpoint teardown. The well-formed reservation is published by its owning producer through the same queue instance. An invariant failure latches the adapter unavailable.

The owner checks the published payload against the exact envelope identity. The first version keeps one outstanding worker request. The prepare callback reserves the request slot before accepting the command. If the slot is full or the previous decision still awaits delivery, it returns `RetryLater` without popping the quote. The commit callback consumes the matching payload and publishes its reserved request. The background worker reserves its result slot before removing a request. It calls the QD1 evaluator and publishes the corresponding result only after evaluation returns. Any unavailable decision stops subsequent evaluation. The result is recorded only if QD1 exposes the matching durable record, including a durable terminal rejection. Exact replay identifies an existing historical record. A failure with unconfirmed persistence or an unavailable reference is returned as unresolved, even when the caller observes the diagnostic.

The owner registers one fixed completion port. It checks the outstanding request identity and retains the result when its caller-facing output slot is occupied. The next tick can deliver the outstanding decision even when a later quote is already at the head of the ordinary queue. Population, reservation and consumption on both owner paths use preallocated value slots. The producer, owner and worker each bind their own queue ends. Storage, waits and joins run outside the owner tick.

## Restart and faults

Startup recovers QD1 on the worker before enabling submission. The worker reads the saved records under the existing writer and reference checks. Startup exposes the verified historical prefix as inspection data outside the owner tick. The first new quote follows the last durable quote sequence. Callers can also resend a recovered quote to obtain its existing QD1 replay outcome. A locked decision history or unavailable current reference prevents live submission. Historical inspection keeps QD1's exact quote, timestamp and decision. Routing authority stays with the existing Risk, OMS and Outbox checks.

Input acceptance transfers a volatile quote. An interrupted worker can leave an accepted quote absent from QD1 or already durable. After joining the worker, callers recover QD1 and resume from the recovered sequence. They keep the original quote and evaluation time for any missing suffix. Unknown durability or missing authority pauses new input until that recovery runs. Shutdown must join the worker and account for every accepted submission ID as observed complete or unresolved. Accepted work whose completion was unseen remains unresolved until comparison against the recovered QD1 prefix.

## Existing application path

Migrate the quote setup in the existing GRC2 Strategy-to-route simulation in `tests/grc2_causal_flow_v1_test.cpp`. It currently calls the QD1 evaluator synchronously to prepare the candidate receipt for the downstream route chain. Drive that quote through the application adapter, join the Strategy writer and reopen QD1 through the existing background reader before retrieving the receipt. Feed the same verified receipt into the unchanged route flow. The independent Strategy fixture exercises multi-quote scheduling and faults, while this joint fixture proves adoption by the existing simulation.

## Acceptance

1. Drive the existing QD1 quote evaluator from an application-level Strategy adapter through the shared Event Loop. Compare candidate and no-signal decisions and record frames with direct QD1 over the same quote/time input. Each separate file has its own header identity. Verify its full bytes remain stable across reopening that same file.
2. Pause the worker with quote A in flight, queue B and fill the producer queue with C. Observe bounded backpressure. Release A and show that its completion is delivered while B waits, then B and C advance in order. Hold the caller's output slot full and prove that the completion remains pending.
3. Exercise duplicate, gap, incorrect source, stale reference, injected sync failure, and shutdown after request acceptance. Assert no success completion for an unknown durable outcome. Restart and compare the exact recovered prefix before accepting more quotes.
4. Measure owner tick and worker decision wall time separately under the same local workload. Record configuration, capacities, compiler, samples and failure counts. Extend Linux owner tracing with an injected storage call and a clean run. Verify the normal Strategy owner tick allocates no memory and performs no storage calls.
5. Run macOS and Ubuntu Debug/Release at the proposed commit with independent review and postmerge CI. Count a second domain only after this actual Strategy adapter and the existing execution adapter both pass. Record the migrated caller and the prior synchronous path in Issue #5.

The delivery boundary is single-host offline simulation. Live feed and venue evidence, physical power-loss behavior, and a complete applicability count for other domains remain separate acceptance items.
