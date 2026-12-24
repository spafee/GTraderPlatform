# ADR-0019 Runtime message transport

> 本文涉及 GRO2 外发、存储门禁及全读专项的内容已失效。见 [ADR 0034](ADR-0034-MEMORY-ONLY-EXECUTION.md)。

Status: Accepted for offline development.

Use the same versioned frame for in-process delivery and connected Unix and
TCP streams. Business modules own payload schemas, idempotency,
source sequencing and the decision to commit. Network workers own connection
setup, peer authentication, socket I/O and limits. Owner ticks exchange bounded
slots with workers. They may retain a message under backpressure and continue
polling completions.

The V1 frame begins with a fixed 76-byte header. All integers are unsigned
big-endian. The fields are `GTRM`, wire version `u16` equal to 1, reserved
`u16` equal to 0, payload bytes `u32` (0 through 65536), and nonzero message
kind `u32`. Seven `u64` values follow in order: event ID, tenant, partition,
producer, producer sequence, correlation and causation. The last `u32` is
the logical event schema version, currently 1. The remainder is exactly the
declared payload. The message kind identifies the registered payload schema.
An incompatible payload uses a different kind or a version inside its schema.
Receivers reject unsupported wire versions and over-limit frames before reading
a payload. A complete frame decoder rejects trailing bytes.

An adopted stream endpoint owns one fixed transmit slot and one fixed receive
slot. It allows one nonblocking read or write per poll. It reads only through
the end of the current frame and holds that frame until the caller releases it.
EOF at a frame boundary closes the receive side and permits pending replies.
EOF during a frame is a truncation. An invalid frame, truncation or I/O error
ends the logical connection. Application code can correlate an uncertain send
after reconnect with its original idempotency key. The transport does not
replay it. A locally queued frame, bytes written to a socket, peer queueing and
the business acknowledgements in `CONTRACTS.md` are distinct observations.

The V1 in-process bus subscription matches tenant and message kind. The
additive V2 subscription may also select exact partition and producer IDs;
zero in either selector is a wildcard. V1 subscriptions retain wildcard
semantics and their existing aggregate layout. Source selectors are delivery
filters, not business authorization. A message with no matching subscriber
returns `NoSubscriber`.
A producer reserves every matching slot before publishing. If any slot is
full, it releases those reservations and can retry without duplicate delivery.
Each subscriber becomes able to read as its own slot is published. A consumer
holds its frame until it discards it.

The Strategy quote adapter uses kind `0x51424f31` (`QBO1`). The envelope
carries tenant, feed, partition, source sequence and the transport event ID.
Its big-endian payload carries epoch, venue, instrument, exchange time,
receive time, calendar ID and calendar revision as seven `u64` fields.
Next are the trading day as `u32`, bid and ask ticks as signed 64-bit values,
bid and ask lots as `u64`, and the simulation evaluation time as `u64`.
The Strategy subscriber checks tenant, partition, feed and epoch before it
submits the quote. The owner allocates its own local submission ID. Tests
submit the same quote to a receiver thread via the bus and publisher
processes over Unix and TCP. The owner ticks separately. Tests retain a
message during Strategy backpressure and retry it, then exercise QD1 recovery
and the simulated downstream route. The timestamp
is the shared simulation clock. A live integration needs a trusted freshness
clock and transport authorization.

The Execution Ingress adapter uses kind `0x54525031` (`TRP1`). Its envelope
stays the source event identity and sequence. The payload is eight big-endian
`u64` fields (source epoch, execution ID, order ID and revision, account,
venue session, venue and instrument), a side byte, quantity as `u64` and
price as signed 64-bit ticks. The GRC2 storage owner checks the source epoch
and requires route wiring before queuing a transport message. The worker
verifies the route proof before economic admission. A failed proof leaves
an unclassified raw report for recovery and investigation.
For a connected stream, the execution projection adapter checks the peer's
configured tenant, producer, partition and epoch and passes TRP1 frames to the
owner through a bounded single-producer, single-consumer queue. The worker
stops reading while the queue is full. The partition owner retains the queue
front when storage is backpressured or temporarily unavailable. The caller
supplies the connected descriptor and its authorized source scope.
The offline acceptance routes Gateway fills through the bus, Unix streams
and loopback TCP and checks valid recovery, wrong-epoch rejection, rejection
without route wiring, and wrong-session raw quarantine across restart.
The stream adapter sends no acknowledgements. Applications that need remote
confirmation must relay the appropriate business completion separately.

The optional `SourceBoundUnixReceiverV1` worker gate consumes a connected
AF_UNIX stream only when its peer UID and GID match configured numeric values.
It checks tenant, partition, producer and kind before exposing a borrowed
frame. A mismatch closes that connection. This does not separate processes
that share UID/GID, and it does not replace the Execution adapter's source
epoch and business validation. The existing connected stream adapter remains
available for offline tests; callers must explicitly choose the bound gate.
The GRC2 Execution stream adapter accepts either port type. Its offline Unix
route uses the bound gate; a wrong source is rejected before handoff and the
closed connection cannot later queue a valid frame. Its TCP loopback route
continues through the raw port as an explicit offline fixture.

An opt-in authenticated TCP route now uses a 32-byte per-source key and
AF_INET/AF_INET6 connected streams. A three-frame ATC1/ATR1/ATF1 challenge
binds tenant, partition, producer, kind and source epoch to a fresh session
key. Business frames retain the GTRM envelope and append an ordinal and
HMAC-SHA-256 inside the payload capacity. The receiver verifies source,
ordinal and MAC before returning the original TRP1 payload. GRC2 still
checks its configured source epoch, route proof and durable ingress before
economic admission. The authenticated route remains offline and simulated;
it does not encrypt frames, attest host ownership or enforce a fencing term.
Independent physical-host acceptance remains deferred.

Network access
outside local test processes requires a separately configured authenticated
connection and scope authorization. Rolling deployment starts with consumers
configured to recognize the new payload kind and leaves existing journal
formats and endpoints usable during migration. Rollback selects the previous
configured route and lets already queued messages settle before teardown.

## Live QD1 routing in the offline partition

Strategy can opt in before startup to emit process-local QD1 candidate
receipts with a per-prefix byte limit. It issues them only after a new
candidate is written and synced using native journal I/O. A stored decision
can still be delivered when its prefix exceeds the receipt limit.

A fresh GRC2 partition can retain these proofs within a configured byte
budget. Before bootstrap, the execution owner binds the command to the
receipt's candidate index, intent, Strategy configuration, QD1 path and
GRF cut. Before Ready, Claim and economic admission, the storage worker
reads and verifies the exact historical prefix while Strategy holds its
write lock. The queue copies references to the bounded proof.

GRO2 V4 marks plans that require a live proof for new claims and economic
admission. The frame size remains 404 bytes. The legacy V1–V3 recovery paths
remain available. After restart, V4 Unknown and historical QD1 evidence
can validate a previously classified fill. A V4 Ready alone provides no
authority for a new Claim. Late reports that lack the live evidence stay
raw. A recovered partition currently uses the historical routing mode.
