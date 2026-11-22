# 2026-11-22: disposable-volume disk-full probe

Scope: offline simulated ingress only. This probes an actual macOS HFS+ filesystem returning `ENOSPC`; it does not test a failing storage controller or an `fsync` syscall error.

The manually invoked `gtrader_ingress_diskfull_probe` refuses paths on the same device as their parent and filesystems over 64 MiB. It creates a new WAL, fills the disposable volume until `write` returns `ENOSPC`, then appends one normalized simulated trade. A successful probe requires `IoError`, `TransportAccepted`, an unhealthy writer, and zero Ledger facts. It is compiled by CI on macOS and Linux but is not run by CTest because CI does not provide a disposable mounted filesystem.

Local commands on macOS AppleClang 17, with two fresh 32 MiB HFS+ disk images:

```sh
cmake -S . -B /tmp/gtrader-path-identity-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/gtrader-path-identity-debug -j 4
ctest --test-dir /tmp/gtrader-path-identity-debug --output-on-failure
hdiutil create -size 32m -fs HFS+ -volname GTraderFault20261122 /tmp/gtrader-fault-20261122.dmg
mkdir -p /tmp/gtrader-fault-volume
hdiutil attach -mountpoint /tmp/gtrader-fault-volume -nobrowse /tmp/gtrader-fault-20261122.dmg
/tmp/gtrader-path-identity-debug/gtrader_ingress_diskfull_probe /tmp/gtrader-fault-volume
hdiutil detach /dev/disk4

cmake -S . -B /tmp/gtrader-path-identity-release -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/gtrader-path-identity-release -j 4
ctest --test-dir /tmp/gtrader-path-identity-release --output-on-failure
hdiutil create -size 32m -fs HFS+ -volname GTraderFaultRelease /tmp/gtrader-fault-release-20261122.dmg
mkdir -p /tmp/gtrader-fault-release-volume
hdiutil attach -mountpoint /tmp/gtrader-fault-release-volume -nobrowse /tmp/gtrader-fault-release-20261122.dmg
/tmp/gtrader-path-identity-release/gtrader_ingress_diskfull_probe /tmp/gtrader-fault-release-volume
hdiutil detach /dev/disk4
```

Observed on both builds:

```text
filler_bytes=32731136 filler_errno=28 append_status=10 ack=0 healthy=0 facts=0
```

`28` is `ENOSPC`, `append_status=10` is `IoError`, and `ack=0` is `TransportAccepted` in the current enums. Debug and Release CTest each passed 4/4 at the time of this probe. Both temporary disk images and mount directories were removed after detaching. A complete frame that reaches the OS but fails a later `fsync` can have uncertain durability.

The later `execution_ingress_fsync_fault` CTest injects `EIO` at the production WAL `::fsync` symbol using test-executable interposition. It asserts exactly one injected sync attempt, `IoError`, only `TransportAccepted`, an unhealthy writer, zero durable sequence and zero Ledger facts. It forwards all other syncs to the system implementation. This covers the failing syscall return path on both CI platforms; it does not supply evidence of physical storage-device failure or identify whether a fully written frame would survive a real crash after an uncertain sync.

The same test checks an independent partition/file while the WAL fault is active: that partition reaches `BusinessApplied` and recovers after restart. It then restarts the failed partition three times. Because this deterministic fault leaves a complete frame in the local page cache, each recovery sees exactly one fact and an upstream replay returns `Replay` without adding another. This proves the observed uncertain-ACK replay case and per-file isolation, not every possible persistence outcome after an actual device failure.

It also models the other uncertain outcome by discarding the unacknowledged frame after the injected sync failure. Recovery then sees an empty WAL; a retry appends and applies exactly one fact. This is a deterministic loss simulation, not evidence that the OS will discard a complete frame on a real device.
