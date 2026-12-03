# GRC2 source-bound Unix ingress

Status: offline design. This branch stacks on the Runtime source-bound receiver in PR #199. The user has authorized direct implementation and deferred independent physical-host tests.

## Intent

The reusable Unix source gate in Runtime currently has no production application call site. GRC2's existing stream adapter checks tenant, partition, producer and epoch after `StreamMessagePortV1` exposes a frame; a wrong-source frame is released and the connection remains open. Connect the local Unix route to the new gate so peer credentials and source envelope are checked before business handoff. Keep the raw port route for loopback TCP tests until a separately authenticated TCP binding exists.

## Interface and ownership

Add `Grc2TradeStreamIngressV1::poll_worker(runtime::SourceBoundUnixReceiverV1&)` as an overload. The caller owns the receiver and descriptor; the adapter never stores or destroys it. It reserves one queue slot before reading, as today. `Pending`, `WouldBlock`, `Closed`, `Forbidden` and transport errors retain their current mapping. `WrongSource` aborts the reservation and returns `Rejected`, but the gate has already destroyed the stream; subsequent calls remain rejected and never admit a frame. A well-scoped TRP1 still passes the adapter's epoch and payload checks. The existing `poll_worker(StreamMessagePortV1&)` and its wrong-source release behavior remain for callers that have their own authenticated channel.

Use one private templated worker method to keep queue reservation, source epoch validation, frame copy and release identical for both port types. `WrongSource` is handled before any payload decoding. No new acknowledgement or durable result is implied by `Queued`.

## Offline route and tests

Migrate the Unix mode of the GRC2 trade-stream fixture to construct a `SourceBoundUnixReceiverV1` from its connected descriptor and explicitly configured tenant, partition, producer, TRP1 kind and expected effective UID/GID. The existing wrong-epoch then valid-frame sequence must still return `Rejected` then `Queued`; the source gate does not replace epoch validation. TCP mode stays on the raw port.

Add a focused Unix adapter test with a wrong producer or partition frame. It must return `Rejected`, close the connection and leave the handoff queue empty. It must not submit any business fact. Validate local macOS Debug/Release, hosted Linux/macOS Debug/Release on exact HEAD, independent review, and post-merge main CI. No live orders, market feed or external effects.

## Limits

Unix peer UID/GID are an OS identity boundary only when producers have distinct credentials. Same-credential processes can impersonate each other's envelope IDs. TCP remains a local test transport without peer authentication in this slice. The app must still validate source epoch, route proof and durable authority. Independent physical-host experiments remain deferred.
