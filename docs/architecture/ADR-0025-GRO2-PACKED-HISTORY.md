# ADR 0025 · Exact verification of lossless GRO2 snapshots

Proposed for offline simulation. Existing G2A1 and monolithic writers keep
their exact read contracts. Local macOS and Linux files do not attest to
the readability of unseen bytes. A tree, timestamp or file notification
alone cannot detect an EIO on a cold block before publication.

## Decision

Introduce an opt-in **fresh** frozen history from a complete canonical
frame stream held by its serialized owner. Rebuild the plan and token
indexes and reject invalid ordering, repeated identities or duplicate risk
tokens before publication. Never accept an unverified external file as an
incremental replacement for existing history. Keep independently custodied
receipts. Validate the complete packed source against a separate exact
replica. Bind both identities, physical and logical lengths, encoded and
decoded SHA-256 digests, paths, activation and active limit to the
retirement and manifest chain. The active WAL, durable cut store,
Ready/Unknown protocol and settlement offsets keep their existing meaning.
Only recovery and historical evidence extraction need to expand the frozen
prefix. Each live WAL check before an ACK reads all physical bytes of
both copies and checks the sealed chain. Standalone split extraction
verifies the archive and tail under the snapshot receipt. It cannot grant
send authority. No cached success authorizes an ACK.

G2Z1 stores columns of two interleaved frame sequences. Constant and
arithmetic columns need fixed storage. Arbitrary values need more bytes.
The unit of work is the exact physical representation, independent of
expanded pair count for affine histories. Worst-case unstructured data
still requires linear reads. Seals, recovered indexes and other journals
have separate costs. Measure the varied case alongside the existing fixture.

## Live rotation

The serialized manifest owner may transfer its plan map, frozen sorted
token vector and appended token set only from its own full, retired packed
writer. Verify the root binding, every earlier seal, store receipt, retained
cut and current bytes before releasing the old writer. Reopen and verify
the seal independently and require the same receipt. The successor must
be empty. Read and verify both copies and all seals before installing the
index. Keep the final sync, byte check and manifest publication fences.
Any failure after releasing the old leases discards the transferred index.
Only the in-process handoff can skip decoding the same records. Process
restart and interrupted rotation always rebuild from authenticated bytes.

## Local rollback witness for new packed stores

Pass the same absolute witness path to packed genesis and manifest publication.
This selects a G2W3 retirement marker. Its digest includes the path. The
manifest root additionally binds both file names, devices and inodes. Reserve
a separate, durable directory outside the source and manifest trees. Keep
the returned receipt and witness under custody independent of route storage.
The benchmark places them on the same volume in different directories and
simulates a rollback of the route files alone. It has no independent fault
domain.

A witnessed manifest requires an empty initial cut. A writer obtains the
exclusive manifest and witness locks and binds the selected cut store with
`bind_writer` on the serialized storage owner. An unbound raw WAL can be
audited but cannot append or seal. The owner rejects a missing manifest or
witness for G2W3. A binding is process-local and cannot be reassigned while
the old writer or a pending binding retains it. Releasing the manifest or
replacing its store invalidates that writer.

G2H1 stores one 232-byte record. Integers are unsigned big endian.

| Offset | Bytes | Contents |
| --- | ---: | --- |
| 0 | 8 | G2H1 and four zero bytes |
| 8 | 32 | Witness-bound manifest root |
| 40 | 8 | Generation index |
| 48 | 32 | Latest chained manifest record digest |
| 80 | 120 | Canonical active cut including identities, logical base and SHA-256 |
| 200 | 32 | SHA-256 of bytes 0 through 199 |

A frame sync and exact byte check precede durable cut retention. Recheck the
manifest and selected store after the callback, advance the witness exactly
one frame, sync it and verify it before returning success. Rotation instead
requires a verified predecessor seal and advances one generation to an
empty successor. Recheck both histories, identities and the selected cut.
Failure during a write invalidates that binding. A torn record or mismatch
between the files on restart blocks recovery. Preserve all objects for
independent reconciliation. Never reinitialize a missing witness, select
the smaller cut or promote a later cut automatically. If a sync reported
failure but all complete objects survived, cold recovery can resync, verify
and recover the durable Unknown.

The witness is a bounded additional check. A coordinated rollback of every
object including the independent witness is outside this model. There is
no device guarantee that an unread byte remains available. Both historical
copies, the seal chain and the local journals retain their exact read checks.
Only an independently qualified storage system with synchronous full-range
fault invalidation and writer fencing could replace them. A digest or a
successful witness check alone never grants Gateway publication.

Use `--history-format packed-varied-witness` with the persistent soak tool
to include 12 irregular Ready columns and the witness. G2Z1 holds at most
41,527 complete pairs in a 32 MiB decoded genesis. Count witness reads
inside GRO2 pread bytes. Account for two separate witness syncs per pair
plus one per rotation. Check both the offer deadline and rolling one-second
minimum. The performance acceptance command for a local Release build is

```sh
python3 -B tools/gro2_persistent_soak.py \
  --binary build/gtrader_grc2_route_outbox_v1_test --build-type Release \
  --history-format packed-varied-witness --history-pairs 41527 \
  --active-segment-frames 4096 --durations 30 300 --rate 20 \
  --require-on-time --require-rolling-pps 20 --output-dir /tmp/gro2-witness-run
```

## Migration and rollback

Use fresh paths under exclusive custody. Persist a blocking marker and
parent before the new source can be opened. Partial publication must not
yield a receipt. Leave incomplete paths quarantined. No conversion,
deletion or in-place replacement of existing stores is authorized.
An old binary cannot resume packed storage. Before any append a new
genesis can be discarded by its owner. After an append, pin a capable
reader and preserve all cuts and identities until an independently verified
migration is available. Never roll back to an older cut.
