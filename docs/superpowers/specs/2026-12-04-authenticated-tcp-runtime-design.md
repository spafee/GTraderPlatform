# Authenticated TCP Runtime source gate

Status: implementation design for offline and simulated transport. ADR-0019
remains the message-frame and owner/worker boundary.

## Problem and scope

The Runtime currently accepts a connected TCP descriptor as an unbound stream.
An application can compare envelope source fields, but a remote peer can
claim those fields. The local Unix gate binds a peer UID/GID to one configured
source; TCP needs a corresponding cryptographic source gate before any remote
frame enters a GRC2 or Strategy worker queue.

The first use is an offline loopback route. Callers provide an already
connected TCP descriptor, an exact tenant/partition/producer/kind/epoch scope,
and a distinct 32-byte operator-managed key for that source. The gate does not
dial, listen, distribute keys, encrypt data, authorize business effects, or
replace source epoch, sequence, route proof and durable ingress validation.
Network confidentiality must come from a separately configured protected
channel when needed. Keys never appear in frames or logs. A shared key grants
the source identity to every holder; separate authorities require separate
keys and controlled key storage.

## Protocol

Both sides require a connected AF_INET/AF_INET6 SOCK_STREAM descriptor, then
set it nonblocking and close-on-exec before authentication I/O. The API is a
bounded worker-side `authenticate_client` / `authenticate_server` call with a
monotonic deadline; an already running connect call is outside this API.
macOS uses CommonCrypto HMAC and Security.framework randomness; Linux uses
OpenSSL Crypto HMAC and nonblocking `getrandom`. Missing crypto or randomness
fails closed. The Linux CMake package records its OpenSSL Crypto dependency.
MAC comparisons run over all 32 bytes without an early exit, and session keys
are wiped on teardown.

The handshake uses three GTRM version-1 frames with reserved kinds `ATC1`
(`0x41544331`), `ATR1` (`0x41545231`) and `ATF1` (`0x41544631`). Each has
the configured tenant/partition/producer in its envelope, event ID and
producer sequence equal to 1, zero correlation/causation, schema version 1.
The server sends ATC1 with exactly 32 bytes of fresh server nonce `Ns`. The
client sends ATR1 with exactly `Nc[32] || client_mac[32]`. The server sends
ATF1 with exactly `server_mac[32]`. No application frame may be queued until
the client verifies ATF1 and the server has sent all of it. Each side reads
exactly one complete GTRM handshake frame at a time, never consumes bytes of
the following frame as handshake data, and rejects a wrong kind, size,
envelope, version or order. TCP coalescing is permitted after the fixed record.

`scope` is tenant, partition, producer and epoch as big-endian `u64` values,
followed by kind as big-endian `u32`. Labels below are their literal ASCII
bytes without a NUL terminator. `client_mac = HMAC(K,
"GTR-CLIENT-V1" || scope || Ns || Nc)`; `server_mac = HMAC(K,
"GTR-SERVER-V1" || scope || Ns || Nc)`; `session_key = HMAC(K,
"GTR-SESSION-V1" || scope || Ns || Nc)`. `K` is the configured 32-byte
nonzero source key. Wrong key/scope, timeout, crypto-backend absence, or
hot-path use closes the descriptor and returns unavailable.

Once authenticated, the sender wraps each existing GTRM frame with an 8-byte
big-endian session ordinal and 32-byte HMAC trailer inside its payload
capacity: `wrapped_payload = original_payload || ordinal || mac`. The wrapped
GTRM header declares this larger payload. `mac = HMAC(session_key,
"GTR-FRAME-C2S-V1" || ordinal || original_frame)`, where `original_frame`
is the exact GTRM encoding with the original payload length in its header.
The only application direction in V1 is client to server.
The receiver requires the next ordinal exactly, verifies the configured source
fields and MAC before exposing the borrowed original message. A missing,
altered, duplicate or out-of-order authenticated frame closes that connection.
Ordinal 1 is first. The sender advances it only after `poll_send` returns
`Sent`; a queued or partial send retains the ordinal. The receiver advances
only when the application releases the borrowed frame. Both close before an
ordinal would wrap past `UINT64_MAX`.
The transport still does not acknowledge business application. Local send
completion means only that the socket accepted bytes. The business owner
retains durable source sequencing and idempotent recovery across reconnects.

The first version is receive-only for the business route. A client sender and
server receiver may not multiplex source identities on one connection.
Application payload capacity is 40 bytes below the GTRM maximum. The receiver
keeps one bounded slot and stops reading while the application holds it;
backpressure does not change source authentication or order.

## Security and lifecycle

The gate authenticates possession of a configured per-source key and integrity
of each frame, including its source envelope. It does not encrypt traffic or
prove that a particular physical host owns a fencing term. Keys must be
provisioned outside this library, protected from unrelated processes, and
rotated by establishing a new connection. A stale holder with the same key can
still authenticate; cross-host HA requires a separate fencing authority and
term check at the economic effect boundary. The server rejects an old session
after local shutdown by closing its descriptor, and a restarted owner must
check the recovered source epoch/sequence before economic admission.

## Compatibility and evidence

The existing `StreamMessagePortV1` and Unix gate keep their contracts. TCP
callers opt in to the authenticated gate; a raw connected port remains valid
only for explicit offline fixtures. GTRM wire version and business payloads
remain unchanged outside the authenticated wrapper.

Tests use loopback TCP and two workers to cover a valid handshake and frame,
wrong key, wrong scope, replayed ordinal, corrupted MAC, partial handshake,
timeout, backpressure and owner-hot-path rejection. Tests also show that a
successfully authenticated frame still requires GRC2 source epoch, route proof
and durable commit before it can become an economic fact. The GRC2 stream
adapter gets an authenticated receiver overload and a test that calls that
overload before queue handoff; a raw `StreamMessagePortV1` remains an explicit
offline fixture route. Run installed Runtime
consumer and exact-head hosted Linux/macOS Debug/Release matrices. Independent
physical-host exercises remain deferred until the operator supplies hosts.
