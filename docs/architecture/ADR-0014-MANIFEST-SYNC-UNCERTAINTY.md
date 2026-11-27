# ADR-0014: Revalidate WAL identities after uncertain manifest publication

Status: Proposed offline recovery contract.

## Requirement

GTM2 publication can fsync its complete file and parent directory, then discover that a registered WAL pathname changed before returning success. The caller receives no publication acknowledgment, but the durable GTM2 file may remain. A later `recover()` can decode that file; decoding alone must not make a stale source set usable.

## Decision

`recover()` continues to expose a structurally valid, durable GTM2 file for inspection. `matches(registry)` additionally checks that every currently named registered WAL is a regular file with its GTS1 device/inode, and rechecks the registry pathname at return. A decoded manifest with a missing or replaced WAL therefore does not match and cannot be used by manifest-backed projections. If the original WAL is restored to its registered pathname and all identities match, the complete durable manifest may again match. As with other fsynced records whose acknowledgment was lost, recovery cannot infer whether the caller received success; the caller must reconcile the durable file and source identities rather than assume absence or issue a new generation blindly.

These checks are local observations. They do not provide an atomic multi-WAL cut, source rotation/retirement, cross-host fencing, or external venue partition authority.

## Verification

Intercept the GTM2 file `fsync`, replace the registered WAL pathname with a new inode, and let the real sync complete. Assert publication returns no result while the GTM2 file remains and decodes; `matches()` and registered-source opening fail while the WAL is replaced. Restore the original WAL pathname, then assert both succeed. Run full macOS Debug/Release CTest and exact-head Linux/macOS CI.
