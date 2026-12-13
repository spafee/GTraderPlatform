# GRO2 continuation seal sync evidence — Issue #322

Base cf26149cece077d492331c4e58587574baa90ca7, macOS arm64, Release.
The WAL test interposes fsync only in its executable. The thread-local
probe is armed for one seal at a time after two active frames. It checks
descriptor types, marker identity and the call sequence. Each EIO case
uses a fresh directory and skips the targeted syscall.

| Failed sync | Expected outcome |
| --- | --- |
| Active WAL | Writer remains healthy and can retry the seal |
| Empty marker or directory | Writer unavailable, incomplete seal cannot publish a successor |
| Final marker | Seal reports failure. Recovery can recheck and sync the complete visible image |

Successful recovery must select one sealed generation, append Unknown once
and reject its duplicate. These are process-visible error paths. They do
not simulate media loss or guarantee survival of unsynced bytes.

## Reproduction

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target gtrader_gro2_wal_v1_test -j6
ctest --test-dir build -R '^gro2_wal_v1$' -V
```

Three consecutive direct runs of the Release test follow in run order.
Only successful controls emit samples. Each interval covers one real
fsync with steady-clock overhead, excluding descriptor inspection.
The four intervals are disjoint within seal and nested in total seal
latency. Do not add them to an enclosing phase. Archive frames describe
segment geometry. These small fixtures cannot establish throughput,
tail latency or the cost share in a loaded worker.

```text
seal archive_frames=2 active_ns=542 empty_marker_ns=375 directory_ns=292 final_marker_ns=52208
seal archive_frames=1 active_ns=500 empty_marker_ns=416 directory_ns=292 final_marker_ns=29125
seal archive_frames=64 active_ns=584 empty_marker_ns=459 directory_ns=292 final_marker_ns=41459
seal archive_frames=2 active_ns=541 empty_marker_ns=375 directory_ns=291 final_marker_ns=31208
seal archive_frames=1 active_ns=459 empty_marker_ns=375 directory_ns=291 final_marker_ns=36125
seal archive_frames=64 active_ns=541 empty_marker_ns=417 directory_ns=291 final_marker_ns=38417
seal archive_frames=2 active_ns=541 empty_marker_ns=459 directory_ns=292 final_marker_ns=36166
seal archive_frames=1 active_ns=541 empty_marker_ns=416 directory_ns=292 final_marker_ns=31542
seal archive_frames=64 active_ns=583 empty_marker_ns=417 directory_ns=292 final_marker_ns=34042
```
