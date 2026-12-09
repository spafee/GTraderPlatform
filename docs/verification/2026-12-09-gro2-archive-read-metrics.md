# GRO2 archive read accounting (offline)

The test-only GRO2 read metrics now separate active-file `pread` bytes from
successfully validated archive-file bytes. The latter includes catalog,
segment, and retirement-marker reads made by `read_archive_file`. It excludes
failed or partial archive reads, cut-store reads, metadata calls, and reads in
other modules. It is therefore a lower bound on archive read traffic, not a
process-wide physical I/O measure. Existing integrity validation is unchanged.

The persistent-worker fixture emits `gro2_archive_bytes_read` for each pair;
the soak report sums it as `gro2_archive_bytes_total`. A rotating fixture
asserts the total is positive. Both metrics are compiled only with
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
