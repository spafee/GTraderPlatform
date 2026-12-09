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
the prior 300-second sample and warrants investigation before treating the
segment-capacity result as a sustained-load acceptance. The measurement is a
serialized producer fixture with no queue backlog, so it does not identify
whether the growth comes from retained-history reads, rotations, host noise,
or another worker cost.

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
