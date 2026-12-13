# GRO2 verification bounds and trust assumptions

## Decisions for local files

Keep full content checks for the source, archives, frozen tail and sealed
generations. The retained receipts identify expected bytes and file identities.
A receipt cannot prove that a later read of the same inode will still yield
those bytes. An advisory lock, read-only permissions, cached digest or
unchanged timestamps cannot establish that property. The rotation crash test
changes the first sealed generation while a newer writer exists. Any design
that skips this file would miss the required rejection.

The locked-source comparison in split_matches_locked_source now requests
at most 64 frames (25,856 bytes) per read and uses a fixed scratch array.
At 8192 frames the old additional buffer required 3,309,568 bytes.
This exchanges smaller scratch space for up to 128 source reads per full
8192-frame segment, before short reads or retries. The archive buffer,
catalog and identity snapshots are separate. Full verification still scales
with retained bytes and file count. The baseline and Owner matrices predate
this change. See [post-change results](bounded.csv) for the bounded read implementation.

The split visitor runs only after the entire part matches. The original
path and descriptor checks bracket the scan. Commit ACK, rotation seal,
cut retention, Unknown and Gateway publication ordering remain unchanged.
The 4096-pair crash test measures the maximum requested source read and
requires exactly 8193 frames in one complete healthy scan. An injected
failure on the final byte must make a pending plan unavailable and prevent
its Unknown append. A subsequent clean read must still find Ready.

## Conditions for an incremental path

An incremental design needs an independently trusted storage authority
covering the complete historical byte range and all names used for recovery.
It would have to guarantee that a change or loss anywhere in the sealed
history invalidates a generation before the next dependent operation.
Proofs for a requested range alone cannot detect latent damage elsewhere.
The authority must also fence previous writers and bind a monotonic generation
to the manifest, prefix length, content commitment, source identity and
active cut. Recovery must reject rollback, gaps, replaced paths and
unavailable proofs before making a permit usable.

Neither local storage backend in this experiment supplies that authority.
Keep the full path until a backend passes the same corruption, identity,
old-writer, interrupted-seal, pre-ACK crash and duplicate Unknown tests.
Measure any candidate against the same history, rate and duration matrix
including resource use and the slowest completion. No cached validation
result is accepted as permission to publish.

## Matched local check

[Sixteen observations](source-blocks.csv) compare macOS Release trees
`78cf704e6ca388d84bf21fdb81717e68773bd12a` and
`eee3fbf32cc11dd2f25c9cb6576fe7cd4714d05f` (blocked). Both combine the
same dual recovery and file cut candidates. Four rounds alternate which
binary runs first. Each invocation uses route-retained-history, 4096 pairs,
8192 archive frames, zero warmups and two measured runs.

| Per fixture | Before | Blocked |
| --- | ---: | ---: |
| Counted pread calls, Ready plus Claim | 123 | 4441 |
| Bytes counted by the pread probe | 112591368 | 112591368 |
| Median fixture peak RSS in bytes | 24100864 | 20774912 |
| Median combined Worker service in ms | 101.144 | 92.787 |

The probe covers instrumented reads only. Smaller requests increase syscall
count substantially. Eight trials per variant on one host do not establish
a latency improvement or predict throughput on another filesystem. The
integrity case is the complete read and injected failure test, independent
of the timing comparison.
