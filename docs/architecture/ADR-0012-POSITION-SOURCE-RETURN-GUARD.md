# ADR-0012: Position projection source identity at return

Status: Proposed offline guard.

## Requirement

An already opened Ingress journal can retain a healthy descriptor after its WAL pathname is replaced. The source-supplied V1 position rebuild previously accepted that detached descriptor and returned a projection. The registry overload checked source identity while opening but did not recheck it after reading the facts. A returned projection must not represent a source whose currently named WAL differs from the held descriptor at the observed return boundary.

## Decision

The shared V1 rebuild checks each source's pathname identity before and after reading its facts. The registry overload also rechecks the GTS1 registry pathname and all opened source path identities before returning. A mismatch returns no projection; it does not produce a partial or zero-valued result. The manifest-backed path retains its separate required-source and generation checks.

This is a local pathname guard, not an atomic cross-source snapshot or cross-host fencing protocol. A swap after the final check still requires callers to treat the projection as an observed result tied to its source cursors, not as perpetual source ownership.

## Verification

Replace the pathname of an open, healthy WAL with a copy on a new inode and assert source-supplied rebuild fails closed. Run the full macOS Debug/Release tests and exact-head Linux/macOS CI. Keep the PR Draft.
