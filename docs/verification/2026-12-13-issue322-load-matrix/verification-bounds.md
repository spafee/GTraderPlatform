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
with retained bytes and file count. The published load matrices predate
this change and give no estimate of the new throughput.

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
