# ADR-0019 Runtime message transport

Status: Accepted for offline development.

Use the same versioned frame for in-process delivery and connected Unix and
TCP streams. This slice provides the frame codec and the connected stream
port. Business modules own payload schemas, idempotency,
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

The next integration is normalized quotes through the existing Strategy owner
and QD1. Use the same quote from a queue, a separate process over Unix and TCP,
and verify the durable candidate and simulated downstream route. A second
consumer uses the same Bus for an existing Ingress interaction. Network access
outside local test processes requires a separately configured authenticated
connection and scope authorization. Rolling deployment starts with consumers
configured to recognize the new payload kind and leaves existing journal
formats and endpoints usable during migration. Rollback selects the previous
configured route and lets already queued messages settle before teardown.
