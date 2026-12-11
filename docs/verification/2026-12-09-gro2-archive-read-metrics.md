# GRO2 archive read accounting (offline)

The test-only GRO2 read metrics report bytes returned by `pread`, successfully
validated archive-file bytes, and successfully verified retained cut-store
bytes. Archive bytes include catalog, segment, and retirement-marker reads
made by `read_archive_file`, which uses `journal_read_exact_v1` rather than the
GRO2 `pread` helper. Cut-store bytes are a subset of GRO2 `pread` bytes and
measure complete content and file-identity validations; do not add them to the
`pread` total. Failed or partial reads, metadata calls, and reads in other
modules are excluded from the attributed counters. These are syscall and
validation counters, not process-wide physical-I/O measurements. Existing
integrity validation is unchanged.

The persistent-worker fixture emits `gro2_archive_bytes_read` and
`gro2_cut_store_bytes_read` for each pair; the soak report sums them as
`gro2_archive_bytes_total` and `gro2_cut_store_bytes_total`. A rotating fixture
asserts both attributed totals are positive. These metrics are compiled only with
`GTRADER_GRO2_IO_METRICS_TESTING` and are for offline diagnosis.

Verification commands for this change:

```sh
cmake -S . -B /tmp/gtrader-daily-20261209-archive-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build /tmp/gtrader-daily-20261209-archive-debug -j 6
ctest --test-dir /tmp/gtrader-daily-20261209-archive-debug --output-on-failure -j 1
GTRADER_GRC2_BENCHMARK_BINARY=/tmp/gtrader-daily-20261209-archive-debug/gtrader_grc2_route_outbox_v1_test python3 -m unittest tests/gro2_persistent_soak_test.py
```

Release and CI results are recorded in the associated Draft PR. No production
threshold or storage optimization is inferred from these counters.
