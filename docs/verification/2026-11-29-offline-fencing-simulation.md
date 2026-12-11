# 2026-11-29 offline ownership/epoch fencing simulation

## Source and boundary

Task: Issue #4's ownership/epoch failover contract, modeled with two logical
nodes and one local durable authority/receiver log. PR #96 final head
`1fdba1294ed681896434cdcd24475dfe83e063b7` merged as
`65177bcb6ade6807dcaee04fbb86945f863fd2f3`. The library remains separate
from live Ingress, Gateway, OMS and retirement writes. No venue ACK, order,
external effect, WAL deletion or production HA was attempted. Local `flock`,
device/inode and fsync are not cross-host fencing.

## Local commands and observed results

```sh
cmake -S . -B /tmp/gtrader-fence-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build /tmp/gtrader-fence-debug -j4
ctest --test-dir /tmp/gtrader-fence-debug --output-on-failure -j4

cmake -S . -B /tmp/gtrader-fence-release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build /tmp/gtrader-fence-release -j4
ctest --test-dir /tmp/gtrader-fence-release --output-on-failure -j4
```

AppleClang 21.0.0.21000101, macOS: both full builds succeeded; Debug
69/69 CTest passed in 12.72 s, Release 69/69 passed in 11.08 s. The new
`simulated_epoch_fence_v1` target passed in both configurations. The local
test uses fresh disposable files under `/tmp`; it is not a two-machine test.

The focused test exercises an old owner still alive after reassignment,
simultaneous process attempts to submit and reassign, replay across terms,
same-ID payload conflict, a surviving unacknowledged effect/grant after
sync failure, partial grant/effect writes and recovery, process exit after
sync, torn tail truncation, complete frame corruption, corrupt length that
must not rewind the term, replacement during sync, and copied-inode
replacement. A moved old inode may hold an unacknowledged frame; the
simulator guarantees no successful ACK after it detects the pathname
change, not atomic absence of a write to that orphaned inode.

A same-object two-thread regression was added after the first PR head:
one call writes an effect and then receives an injected fsync failure while
a second call queues a grant. Before the object mutex, the targeted CTest
failed because the queued grant could return a token after the first call
had closed the object; after the fix, Debug and Release targeted tests passed.
Inherited objects also refuse operations after fork before touching the
potentially inherited mutex.

## Independent review and integration

The independent read-only reviewer found a critical initial parser flaw:
corrupting a complete latest grant's length could be mistaken for a torn
tail and roll the term back. The final code validates a separate header CRC
before using the length, and the regression rejects that corruption without
truncation. The reviewer rechecked this and the concurrent-owner, partial
write, zero-term, status-precedence and pathname-contract fixes; no remaining
Critical or Important code finding was reported. The reviewer did not run
the test suite independently. The follow-up reviewer found no Critical or
Important issue in the object mutex/PID guard patch. Test-only fault hooks
must not reenter the same object.

The combined PR #96 HEAD `1fdba1294ed681896434cdcd24475dfe83e063b7` passed
Ubuntu/macOS Debug/Release CI in run `46250231349`; all four Configure,
Build and Test jobs succeeded. PR #96 merged as
`65177bcb6ade6807dcaee04fbb86945f863fd2f3`; post-merge main run
`46250722808` passed all four configurations. Issue #4 was updated while
open in [comment #7253891738](https://github.com/spafee/GTraderPlatform/issues/4#issuecomment-7253891738)
and [comment #7254276109](https://github.com/spafee/GTraderPlatform/issues/4#issuecomment-7254276109).
The simulator proves only the specified single-host logical protocol; real
cross-host authority, external-effect fencing and venue termination remain
open.
