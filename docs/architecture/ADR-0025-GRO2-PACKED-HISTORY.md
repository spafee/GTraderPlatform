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

## Migration and rollback

Use fresh paths under exclusive custody. Persist a blocking marker and
parent before the new source can be opened. Partial publication must not
yield a receipt. Leave incomplete paths quarantined. No conversion,
deletion or in-place replacement of existing stores is authorized.
An old binary cannot resume packed storage. Before any append a new
genesis can be discarded by its owner. After an append, pin a capable
reader and preserve all cuts and identities until an independently verified
migration is available. Never roll back to an older cut.
