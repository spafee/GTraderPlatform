# GRO2 Active Segment 64 Repeat Soak

## Scope

This is a repeated offline measurement using the same Release fixture and
source revision as the current-head GRO2 comparison. It ran on one macOS
26.7.3 arm64 Apple M2 host, at one Ready/Claim pair per second, with active
segment capacity 64 and a 512 MiB temporary storage cap. It does not establish
production readiness or 7x24-hour stability.

The 60-second run completed 60/60 pairs. The 600-second run completed 600/600
pairs and 18 rotations. Queue depth remained zero. Final producer schedule lag
was 170 ms, with a 211 ms observed peak. Sampled RSS peaked at 12.5 MiB and was
classified stable across the two halves.

## Finding

The 600-second pair-service median was 46.3 ms overall. Its first-half median
was 25.0 ms and second-half median was 67.7 ms; the sampler classified the
trend as growing. This longer repeat confirms the service-time growth seen in
the prior 300-second sample and blocks treating the segment-capacity result
as a sustained-load acceptance.

Source inspection found repeated integrity work whose cost grows with retained
history. For each Ready and Unknown append, `Gro2WalV1::healthy()` calls
`bytes_match()` before the append. After fsync, `append_verified_frame()` calls
`bytes_match()` again. On a continuation WAL, `bytes_match()` also calls
`continuation_history_matches()`, which walks the verified archive and sealed
segments and recomputes their SHA-256 digests. The pair therefore repeats this
full historical verification across both frames. The retained cut store also
checks its full accumulated bytes before and after each retained-cut append.

This is a code-grounded growing-work path consistent with the timing trend,
but the soak does not measure its time separately and cannot attribute the
observed growth to that path alone. GRO2 `pread` counters are incremented by
`read_prefix_at()`; archive reads use `journal_read_exact_v1()` and are outside
that counter, so the reported per-pair GRO2 read bytes do not represent all
historical bytes read. The fixture is serialized with no queue backlog, which
does not explain the growing service time. Any performance change must retain
the existing trust checks and needs a separately reviewed design plus
instrumentation that accounts for archive and cut-store verification cost.

During the 600-second run the fixture recorded 251,359,120 GRO2 pread bytes,
484,800 active-frame bytes, 1,200 writes and 1,200 successful durable syncs.
No GRO2 write measurement errors occurred. These counts cover GRO2 active WAL
frames and exclude directory, manifest, metadata, filesystem and device-layer
writes. Process I/O counters span all fixture files and are not a device-level
write-amplification measure. RSS is sampled rather than a guaranteed peak.

## Artifacts

- [60-second raw samples](persistent-soak-60s-1pps.jsonl)
- [600-second raw samples](persistent-soak-600s-1pps.jsonl)
- [Machine-readable report](persistent-soak-report.json)

Fixture SHA-256:
`f6fc7d9838be3f1286e7bb2fae85eacfaabad860c3cbc5f1940afa9ee2d3b7ea`.
Source revision: `87064a1966c7c889a911f41989194ae201eb8977`.
