# Source-bound Runtime message routing

Status: offline design for the Bus / IPC / Network Runtime goal. The user
authorized direct implementation of better designs that meet the established
safety and verification standards. Independent physical macOS/Linux host
tests remain deferred.

## Problem and intent

`InProcessMessageBusV1` shares the versioned GTRM frame with Unix and TCP
ports, but subscriptions currently match only tenant and message kind. Two
different producer streams with the same tenant and kind are sent to every
subscriber, so a full queue for an unrelated source can backpressure a valid
source. Applications check source identity after delivery; that keeps their
business state safe but wastes bounded capacity and makes the bus unsuitable
as a reusable source route. The stream port has a similar split: it decodes
frames, while each application must remember to bind them to its configured
source. The existing local TCP tests do not authenticate remote peers.

## Chosen offline slice

Add `MessageBusSubscriptionV2` with exact `partition_key` and `producer_id`
selectors. Keep the V1 struct and its three-field constructor unchanged;
V1 subscriptions translate to wildcard selectors. Tenant and kind stay mandatory.
Zero in either new selector means wildcard, because envelope identities are
nonzero. A publication reserves only matching subscribers; failure to reserve
one matching subscriber aborts every matching reservation. Nonmatching full
queues never cause backpressure. A no-match publication reports
`NoSubscriber`. Do not change the wire frame or business payload schemas.

Migrate the Strategy quote Bus test fixtures and actual Execution trade Bus
route to exact selectors. There is no production Strategy Bus call site yet.
Their existing application checks remain in place as a
second line of validation; bus filtering is a delivery property, not a
business authorization or durable acknowledgement. A subscriber holding a
borrowed frame keeps the same lifetime and backpressure rules.

For connected streams, add a worker-owned, receive-only source-bound receiver.
It accepts ownership of a connected descriptor, checks AF_UNIX family and
peer credentials before constructing its owned `StreamMessagePortV1`. It
verifies tenant, partition, producer and kind before exposing a borrowed
frame. `release_received()` retains the existing lifetime rule. A source
mismatch destroys the owned port, closes the connection and returns an
explicit `WrongSource` result; no
application is allowed to treat `Sent` or `Message` as `BusinessApplied`.
Adoption accepts only an already connected AF_UNIX stream whose OS peer UID
and GID exactly match mandatory configured numeric values. On Linux use `SO_PEERCRED`; on
macOS use `getpeereid`. Invalid type, family, peer credentials or source
configuration consumes and closes the descriptor without exposing frames.
There is no process-name or PID authorization claim. Processes sharing the
same UID/GID can impersonate each other's source IDs; use distinct dedicated
OS identities where this separation is required. Linux and macOS may capture
peer credentials at different points in a connection's life.
The connector stays open until adoption checks finish. A peer that closes
before those checks finish is rejected, even if it has queued frame bytes.

The new receiver is a separate route from `Grc2TradeStreamIngressV1` initially.
That adapter's `poll_worker(StreamMessagePortV1&)` remains source-validating,
and its existing `Rejected` result stays unchanged. Later app integration
must accept the bound receiver explicitly. A wrong-source Bus publication
with no matching subscriber returns `NoSubscriber`; the existing Execution
loop treats that as fatal.

TCP remains the current loopback test transport in this slice. A future
remote route must use a validated TLS peer identity and bind that identity to
the configured source before it can adopt a stream; plain TCP is not an
authenticated cross-host route. No live market feed or venue is connected.

## Validation

- Unit test two source-bound subscriptions with the same tenant and kind,
  plus an explicit wildcard; saturate one source and prove the unrelated
  source still publishes. Preserve atomic fanout for overlapping matches.
- Run the Strategy quote fixture and Execution trade route with exact selectors,
  then inject a wrong producer and partition and verify the business adapters
  still reject them before durable effects.
- Fork a Unix publisher. Verify correct peer credentials and source deliver
  one borrowed frame, wrong expected UID/GID or wrong source closes without
  exposing it, and truncation/backpressure/hot-path protection are retained.
- Local macOS Debug/Release full build and applicable CTest; exact-head
  hosted Linux/macOS Debug/Release, independent review and post-merge main CI.
  Physical independent-host experiments remain deferred.

## Boundaries and migration

Existing V1 three-field subscriptions retain their wildcard meaning, so old
callers continue to receive the same frames. Migrated application routes
specify exact identities and may see fewer irrelevant frames; rollback can
restore the old selectors without changing any journal or wire format.
The source-bound receiver is a technical admission gate only. It does not
authenticate a TCP connection, persist delivery, assign a global sequence,
replay after reconnect or authorize a business effect. The app still verifies
the full source epoch, payload and durable authority before applying a fact.
