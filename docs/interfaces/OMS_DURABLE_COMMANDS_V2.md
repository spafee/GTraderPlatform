# OMJ1 durable OMS command journal

Scope: single-host offline simulation. The journal has an explicit big-endian encoding. The command API and its in-memory types are described in [the execution flow contract](EXECUTION_FLOW_V1.md).

## Frame compatibility

Each frame is `OMJ1 | length:u32 | version:u16 | type:u8 | attempt_status:u8 | arguments:N*u64 | CRC-32:u32 | commit_marker:u32`. The CRC covers all bytes before the CRC and commit marker. The marker is `0x434f4d54`. Length includes the complete frame.

| Frame version | Frame bytes | Argument slots | Command types accepted by recovery | Current writer |
| --- | ---: | ---: | --- | --- |
| 1 and 2 | 100 | 10 | 1–9 | Historical read support |
| 3 | 100 | 10 | 1–12 | Historical read support |
| 4 | 100 | 10 | 1–13 | Historical read support |
| 5 | 100 | 10 | 1–15 | Types 1–13 and 15; type 14 is historical read support |
| 6 | 140 | 15 | 16 | Type 16 |
| 7 | 180 | 20 | 17 | Type 17 |
| 8 | 100 | 10 | 18 | New venue/session-scoped fill |

Types 1–9 cover registration, external and internal reservations and releases, cancellation of available quantity, paired fills, and internal cancel request and confirmation. Types 10–12 cover external cancel request, legacy external fill and legacy external cancel confirmation. Type 13 covers legacy reversal, historical type 14 covers the old venue/session-scoped fill rule, type 15 covers scoped reversal, type 16 covers replacement, and type 17 covers scoped external cancel confirmation. New type 18 carries the same arguments as type 14 but treats its execution identity as `(tenant, venue, session, execution)` independently of the internal pair's `(tenant, execution)`. The unscoped legacy external key `(tenant, 0, 0, execution)` still conflicts with an internal pair in either order. Old type-14 frames retain their original outcome rule during replay. The [encoder and dispatch code](../../applications/oms/src/durable_reservation_ledger.cpp) define the argument order per type. A journal can contain frames from multiple supported versions.

## Execution and recovery

`DurableReservationLedger` owns the local OMS command result and serializes evaluation, append and `fsync` under an exclusive writer lock. The status byte records the result of that attempt, including repeated attempts. For commands recorded under a nonzero tenant and command ID, an exact retry of a successful command returns `Replay`. An exact retry of a rejected command returns its first rejection. Changing the payload under the same key returns `IdempotencyConflict`. Order registration uses the order key and returns `IdempotencyConflict` on duplicate registration. Types 14, 15 and 18 reject missing venue or session with `Invalid` before command lookup. Older readers reject version 8 as unsupported.

`IoError` closes the writer after a durability or identity failure. A complete frame may survive without a returned acknowledgement. For a deduplicated command, retry the same command ID and payload to resolve that uncertainty. Queries on the unhealthy writer return unavailable.

Recovery checks the version, frame size, opcode, CRC, marker and recomputed status before exposing recovered state. Recovery truncates and syncs a final fragment shorter than a header or a short final frame with a valid magic, version and length in its header. An invalid header, corrupt complete frame, unsupported version or replay conflict fails recovery closed. [OMS durability tests](../../tests/oms_durable_test.cpp) cover restart, command outcomes and the local process file-size-limit short-write case.
