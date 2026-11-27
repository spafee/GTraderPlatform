# Simulated retirement publication fence

## Requirement

GTM4 can expose a retired-history classification only after the exact
prepublication source and consumer cut is durably sealed. A source registration,
WAL event, OMS/Risk mutation, correction, or either consumer checkpoint write
must not interleave between the final equality check and the commit marker.
Recovery must reject prepared or partial frames. This is an offline simulated
contract, not a cross-host fence or a venue completeness claim.

## Architecture

The publisher and every local mutator in the cut acquire one per-user runtime
lock file through a fresh open file description and exclusive `flock`. Mutators
take it before their component mutex and hold it through the complete durable
operation and in-memory state update. The GTM4 publisher takes it before its
first readiness capture and releases it only after the sealed frame and parent
directory are synced, rebound and checked. Nested calls in the same thread
reuse the held description; another thread or process opens its own description
and waits. After `fork`, a child closes all inherited fence descriptions in an
atfork handler before attempting a new lock. Inherited durable objects refuse
writes using their construction PID; newly constructed child objects can
recover normally after a single-threaded fork or after exec. A child of a
multithreaded process performs only async-signal-safe work until exec or exit;
the atfork handler closes inherited fence descriptions without using C++
allocation. The current registry, every WAL, OMS/Risk ledger,
both consumer checkpoints, and all correction journals/checkpoints must be
opened healthy by this owner, with their existing per-file `flock` locks.
A raw filesystem writer that ignores advisory `flock`, or a same-user process
that deletes or replaces the fence path, is outside the trusted simulated
adapter contract; this fence does not guarantee detection of those writes.

Use a single runtime guard first to establish an auditable lock order: global
publication file lock, then component-local locks. It serializes unrelated
tenants in this prototype; partitioning it by registry is a later performance
change. The lock file is in a private `.gtrader-sim` directory under the
account home, owned by the user with no group/other permissions. The guard
checks its named device/inode after acquisition. The directory and file must
not be removed or replaced while any simulator process is active.
Do not hold it while waiting for an external venue, transport, or user input.
The final equality check through the sealed marker contains no callback or
virtual call into application code. A diagnostic hook may run before that
check; same-thread reentrant writes are then detected by the exact comparison.

## Code sequence

1. Add a small runtime RAII guard with a per-user lock file and thread-local
   recursion depth. A new process or thread obtains a distinct open file
   description. Document the advisory-lock boundary explicitly.
2. Audit and guard every mutation entrypoint used by the retirement cut:
   GTS1 registration; GTW6 append/classify/cancel/correction; OMS durable
   dispatch; Risk durable append/correction; GRC1/GPC2 capture; GTC2/GTR2
   journal and reconciliation checkpoint writes; GTP1 close and GTT1
   publication. Include the public `commit_durable`, `apply_committed` and gap
   sidecar update entrypoints; `service_gap` releases the guard before calling
   external transport. Keep the guard through fsync and applied-state update,
   not merely around low-level persistence. Do not leave a public alternate
   write path unguarded. GTP1/GTT1 successful pre-sync hooks must still be
   followed by real file fsync.
3. Acquire the same guard around GTM4 capture, prepared-frame write and fsync,
   exact readiness recheck, commit-marker append/fsync, parent fsync, and bound
   recovery. Verify the sealed file is the inode created with `O_EXCL`.
4. Return `Unavailable` when any required object is busy, unhealthy, missing,
   or unbound. Do not use the fence to skip the retained WAL in Risk/Position.

## Validation

- Start an active append and a GTM4 publication on separate threads. Use a
  controlled sync callback to hold the publisher before sealing; prove the
  append cannot commit until the seal is durable. Do not join a blocked writer
  from inside that callback. Repeat with GTS1 registration,
  OMS, Risk, both checkpoints and correction writes.
- Fork from a non-owner thread while another thread holds the fence. The child
  only waits for a signal; after the parent owner releases, a new parent guard
  must acquire while the child is still alive. A single-threaded fork may
  construct fresh child objects, while inherited durable objects reject writes.
- Inject a cut change before acquiring the publication guard and ensure the
  frame remains prepared/unreadable. Crash after body fsync, after marker write,
  after file fsync, and after parent fsync; accept only a fully bound seal.
- Reopen after a later valid active append and both consumer checkpoints
  advance. The historical GTM4 remains readable; a pending current cut is
  never called complete. Reject a late old-epoch append and file replacement.
- Review all guarded write entrypoints, run local Debug/Release full CTest,
  exact-head Ubuntu/macOS Debug/Release CI and post-merge main CI. Keep real
  gateway, venue ACK, WAL deletion and cross-host authorization out of scope.
