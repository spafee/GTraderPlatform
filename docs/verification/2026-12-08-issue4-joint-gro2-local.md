# Issue #4 local GRO2 joint-candidate verification

This historical verification note describes the December 8 joint candidate.
Its old source revision and test totals do not validate the refreshed PR head.
The production changes from that candidate have since been integrated through
separate PRs. The surviving unique change in the refreshed candidate is the
fixed-history GRO2 prefix read counter and its offline CLI regression.

The raw measurements and their original environment are retained in
[the instrumented GRO2 sweep](2026-12-08-gro2-prefix-cost-instrumented-sweep.md).
They were collected on macOS 26.7.3 / Apple M2 using the December 8 candidate;
they are historical diagnostic data, not current-head verification. Their
process-level `pread` counters do not measure physical device I/O, filesystem
amplification, or production owner/queue/network attribution.

The refreshed candidate requires current local validation and exact-head
Ubuntu/macOS Debug/Release CI before it can be considered for merge. Full Issue
#4 acceptance remains broader than this measurement: expanded history/load and
runtime sampling, Linux owner trace coverage, and long-duration stability
remain outstanding. No live orders are involved.
